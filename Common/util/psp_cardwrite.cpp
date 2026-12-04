//=============================================================================
//
// PSP card-write safety for the engine's user files: see psp_cardwrite.h.
//
//=============================================================================
#include "util/psp_cardwrite.h"
#if AGS_PLATFORM_OS_PSP
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <algorithm>
#include <vector>
#include <pspkernel.h>
#include "util/path.h"
#include "util/stdio_compat.h"

extern "C" {
int lr_card_begin(const char *who, unsigned timeout_us);
void lr_card_end(void);
int lr_card_ok(void);
void lr_printf(const char *key, const char *fmt, ...);
}

namespace AGS
{
namespace Common
{
namespace PspCard
{

// ---- RAM file ----------------------------------------------------------------------------------------------------
struct Blob
{
    uint8_t *data = nullptr;
    size_t len = 0, cap = 0;
    ~Blob() { free(data); }
    bool Reserve(size_t n)
    {
        if (n <= cap) return true;
        size_t c = cap ? cap + cap / 2 : 16384;
        if (c < n) c = n;
        uint8_t *p = (uint8_t *)realloc(data, c);
        if (!p) return false;
        data = p; cap = c;
        return true;
    }
};

enum OpKind { kOpWrite, kOpDelete, kOpRename, kOpCopy };
struct Op
{
    OpKind kind;
    String path, path2;          // write/delete: path; rename/copy: path -> path2
    bool overwrite = true;
    Blob *blob = nullptr;        // write: owned
    unsigned tries = 0;
};
// ordered: executed front to back (only the main thread opens user files)
static std::vector<Op> pending;

static bool same_path(const String &a, const String &b) { return strcasecmp(a.GetCStr(), b.GetCStr()) == 0; }

// ---- executing operations (caller holds the card locks: no logging here) ------------------------------------------
static int exec_write(const String &path, const Blob &b)
{
    // temporary file in the same folder (a name the save-slot scan does not match), then renamed over the old file
    String dir = Path::GetParent(path);
    String tmp = dir.IsEmpty() ? String("~cardw.tmp") : Path::ConcatPaths(dir, "~cardw.tmp");
    FILE *f = ags_fopen(tmp.GetCStr(), "wb");
    if (!f) return -1;
    setvbuf(f, nullptr, _IONBF, 0);
    const size_t n = b.len ? fwrite(b.data, 1, b.len, f) : 0;
    const int cl = fclose(f);
    if (n != b.len || cl != 0) { ags_file_remove(tmp.GetCStr()); return -2; }
    if (ags_file_exists(path.GetCStr()) && ags_file_remove(path.GetCStr()) != 0) { ags_file_remove(tmp.GetCStr()); return -3; }
    if (rename(tmp.GetCStr(), path.GetCStr()) != 0) return -4;   // FAT rename does not replace: removed above
    return 0;
}

static int exec_op(const Op &op)
{
    switch (op.kind)
    {
    case kOpWrite:  return exec_write(op.path, *op.blob);
    case kOpDelete: return ags_file_exists(op.path.GetCStr()) ? ags_file_remove(op.path.GetCStr()) : 0;
    case kOpRename:
        if (op.overwrite && ags_file_exists(op.path2.GetCStr()) && !same_path(op.path, op.path2))
            ags_file_remove(op.path2.GetCStr());
        return ags_file_rename(op.path.GetCStr(), op.path2.GetCStr(), op.overwrite);
    case kOpCopy:   return ags_file_copy(op.path.GetCStr(), op.path2.GetCStr(), op.overwrite);
    }
    return -1;
}

static const char *op_name(OpKind k)
{
    return k == kOpWrite ? "write" : k == kOpDelete ? "delete" : k == kOpRename ? "rename" : "copy";
}

// ---- pending list --------------------------------------------------------------------------------------------------
static bool touches(const Op &op, const String &p)
{
    return same_path(op.path, p) || ((op.kind == kOpRename || op.kind == kOpCopy) && same_path(op.path2, p));
}

static void enqueue(Op &&op)
{
    if (op.kind == kOpWrite)
    {
        // latest wins: replace the newest pending write of this path when nothing after it touches the path
        for (size_t i = pending.size(); i-- > 0;)
        {
            if (!touches(pending[i], op.path)) continue;
            if (pending[i].kind == kOpWrite && same_path(pending[i].path, op.path))
            {
                delete pending[i].blob;
                pending[i].blob = op.blob;
                pending[i].tries = 0;
                op.blob = nullptr;
                return;
            }
            break;
        }
    }
    pending.push_back(std::move(op));
}

// What a read of `p` sees, taking pending operations [0, before) into account:
// 1 = data in *blob, 0 = gone, -1 = nothing pending: the card file *card (may be another name after a pending rename)
static int lookup(const String &p, size_t before, const Blob **blob, String *card)
{
    for (size_t i = before; i-- > 0;)
    {
        const Op &op = pending[i];
        if (!touches(op, p)) continue;
        switch (op.kind)
        {
        case kOpWrite: *blob = op.blob; return 1;
        case kOpDelete: return 0;
        case kOpRename:
            if (same_path(op.path2, p) && !same_path(op.path, p)) return lookup(op.path, i, blob, card);
            return 0; // renamed away
        case kOpCopy:
            if (same_path(op.path2, p)) return lookup(op.path, i, blob, card);
            continue; // the copy source stays as it is
        }
    }
    *card = p;
    return -1;
}

static void log_result(const Op &op, int res, bool deferred)
{
    const char *p2 = op.kind == kOpRename || op.kind == kOpCopy ? op.path2.GetCStr() : "";
    const char *arrow = *p2 ? " -> " : "";
    if (res != 0)
        lr_printf("error", "card %s failed (%d): %s%s%s", op_name(op.kind), res, op.path.GetCStr(), arrow, p2);
    else if (deferred)
        lr_printf("note", "card %s done after deferral (%u tries): %s%s%s", op_name(op.kind), op.tries,
            op.path.GetCStr(), arrow, p2);
}

// Runs the pending list front to back under one card lock hold. Returns false when the card was not available.
static bool run_pending(unsigned timeout_us)
{
    if (pending.empty()) return true;
    for (auto &op : pending) op.tries++;
    if (!lr_card_begin("pending user files", timeout_us)) return false;
    std::vector<Op> done;
    std::vector<int> results;
    done.swap(pending);
    for (auto &op : done) results.push_back(exec_op(op));
    lr_card_end();
    // logging only now, outside the lock
    for (size_t i = 0; i < done.size(); i++)
    {
        log_result(done[i], results[i], true);
        delete done[i].blob;
    }
    return true;
}

// Performs `op` now when the card is available and nothing is pending (result in *ok), else queues it.
static void submit(Op &&op, const char *who, bool *ok)
{
    if (!pending.empty() && lr_card_ok()) run_pending(3000000); // older pending ops first (keeps the order)
    if (pending.empty() && lr_card_begin(who, 3000000))
    {
        const int res = exec_op(op);
        lr_card_end();
        if (res != 0) log_result(op, res, false);
        delete op.blob;
        if (ok) *ok = res == 0;
        return;
    }
    const char *p2 = op.kind == kOpRename || op.kind == kOpCopy ? op.path2.GetCStr() : "";
    String path = op.path, path2 = p2;
    const OpKind kind = op.kind;
    op.tries = 1;
    enqueue(std::move(op));
    if (ok) *ok = true; // done later, in order
    lr_printf("note", "card %s deferred (asleep, low memory or busy): %s%s%s, %u pending", op_name(kind),
        path.GetCStr(), *p2 ? " -> " : "", path2.GetCStr(), (unsigned)pending.size());
}

// ---- RAM stream ----------------------------------------------------------------------------------------------------
class CardStream : public StreamBase
{
public:
    // commit: write-mode stream (committed on close); else a read-only view
    CardStream(const String &path, StreamMode mode, Blob *blob, bool commit)
        : StreamBase(path), _blob(blob), _mode(mode), _commit(commit) {}
    ~CardStream() override { Close(); delete _blob; }

    StreamMode GetMode() const override { return _mode; }
    bool    GetError() const override { bool e = _err; _err = false; return e; }
    bool    EOS() const override { return !_blob || _pos >= _blob->len; }
    soff_t  GetLength() const override { return _blob ? (soff_t)_blob->len : 0; }
    soff_t  GetPosition() const override { return (soff_t)_pos; }

    size_t Read(void *buffer, size_t size) override
    {
        if (!_blob || !(_mode & kStream_Read) || _pos >= _blob->len) return 0;
        const size_t n = std::min(size, _blob->len - _pos);
        memcpy(buffer, _blob->data + _pos, n);
        _pos += n;
        return n;
    }
    int32_t ReadByte() override
    {
        uint8_t b;
        return Read(&b, 1) == 1 ? b : -1;
    }
    size_t Write(const void *buffer, size_t size) override
    {
        if (!_blob || !(_mode & kStream_Write) || _failed) return 0;
        if (_append) _pos = _blob->len;
        const size_t end = _pos + size;
        if (!_blob->Reserve(end))
        {
            _failed = _err = true; // never committed: a cut file must not replace the old one
            return 0;
        }
        if (_pos > _blob->len) memset(_blob->data + _blob->len, 0, _pos - _blob->len);
        memcpy(_blob->data + _pos, buffer, size);
        _pos = end;
        if (end > _blob->len) _blob->len = end;
        return size;
    }
    int32_t WriteByte(uint8_t b) override { return Write(&b, 1) == 1 ? b : -1; }
    soff_t Seek(soff_t offset, StreamSeek origin) override
    {
        if (!_blob) return -1;
        soff_t base = origin == kSeekBegin ? 0 : origin == kSeekCurrent ? (soff_t)_pos : (soff_t)_blob->len;
        const soff_t t = base + offset;
        if (t < 0) return -1;
        _pos = (size_t)t;
        return t;
    }
    bool Flush() override { return true; }
    void Close() override
    {
        if (!_blob) return;
        if (_commit)
        {
            _commit = false;
            if (_failed)
            {
                lr_printf("error", "card write not done: out of memory while buffering %s (%u KB); the old file is kept",
                    _path.GetCStr(), (unsigned)(_blob->len / 1024));
            }
            else
            {
                Op op;
                op.kind = kOpWrite;
                op.path = _path;
                op.blob = _blob;
                _blob = nullptr;
                submit(std::move(op), _path.GetCStr(), nullptr);
            }
        }
        delete _blob;
        _blob = nullptr;
        _mode = kStream_None;
    }

    void SetAppend(bool a) { _append = a; }

private:
    Blob *_blob;
    StreamMode _mode;
    bool _commit;
    bool _append = false;
    bool _failed = false;
    mutable bool _err = false;
    size_t _pos = 0;
};

static Blob *load_file(const String &card_path)
{
    Blob *b = new Blob();
    FILE *f = ags_fopen(card_path.GetCStr(), "rb");
    if (!f) return b;
    setvbuf(f, nullptr, _IONBF, 0);
    const file_off_t sz = ags_file_size(card_path.GetCStr());
    if (sz > 0 && b->Reserve((size_t)sz))
        b->len = fread(b->data, 1, (size_t)sz, f);
    else if (sz > 0) { fclose(f); delete b; return nullptr; }
    fclose(f);
    return b;
}

// the current content of `p` (pending or on the card) in a new blob; nullptr: out of memory; *exists = file is there
static Blob *current_content(const String &p, bool *exists)
{
    const Blob *pb = nullptr;
    String card;
    const int st = lookup(p, pending.size(), &pb, &card);
    if (st == 0) { *exists = false; return new Blob(); }
    if (st == 1)
    {
        *exists = true;
        Blob *b = new Blob();
        if (pb->len && !b->Reserve(pb->len)) { delete b; return nullptr; }
        if (pb->len) memcpy(b->data, pb->data, pb->len);
        b->len = pb->len;
        return b;
    }
    *exists = ags_file_exists(card.GetCStr()) != 0;
    return *exists ? load_file(card) : new Blob();
}

std::unique_ptr<StreamBase> OpenWrite(const String &filename, FileOpenMode open_mode, StreamMode work_mode)
{
    Blob *b;
    if (open_mode == kFile_CreateAlways)
        b = new Blob();
    else
    {
        bool exists = false;
        b = current_content(filename, &exists);
        if (!b)
        {
            lr_printf("error", "card write: no memory to open %s", filename.GetCStr());
            return nullptr;
        }
        if (open_mode == kFile_Open && !exists) { delete b; return nullptr; }
    }
    CardStream *s = new CardStream(filename, static_cast<StreamMode>(work_mode | kStream_Seek), b, true);
    if (open_mode == kFile_Create && !(work_mode & kStream_Read)) s->SetAppend(true); // "a": writes go to the end
    else if (open_mode == kFile_Create) s->Seek(0, kSeekEnd);                          // "a+": start at the end
    return std::unique_ptr<StreamBase>(s);
}

std::unique_ptr<StreamBase> OpenPendingRead(const String &filename, bool *handled)
{
    *handled = false;
    if (pending.empty()) return nullptr;
    const Blob *pb = nullptr;
    String card;
    const int st = lookup(filename, pending.size(), &pb, &card);
    if (st == -1 && same_path(card, filename)) return nullptr; // the card file itself
    *handled = true;
    if (st == 0) return nullptr;
    bool exists = false;
    Blob *b = current_content(filename, &exists);
    if (!b || !exists) { delete b; return nullptr; }
    return std::unique_ptr<StreamBase>(new CardStream(filename, static_cast<StreamMode>(kStream_Read | kStream_Seek), b, false));
}

int PendingState(const String &filename, soff_t *size)
{
    if (pending.empty()) return -1;
    const Blob *pb = nullptr;
    String card;
    const int st = lookup(filename, pending.size(), &pb, &card);
    if (st == 1) { if (size) *size = (soff_t)pb->len; return 1; }
    if (st == 0) return 0;
    if (same_path(card, filename)) return -1;
    if (!ags_file_exists(card.GetCStr())) return 0;
    if (size) *size = (soff_t)ags_file_size(card.GetCStr());
    return 1;
}

bool Delete(const String &filename, bool *ok)
{
    Op op; op.kind = kOpDelete; op.path = filename;
    submit(std::move(op), "delete", ok);
    return true;
}

bool Rename(const String &from, const String &to, bool overwrite, bool *ok)
{
    Op op; op.kind = kOpRename; op.path = from; op.path2 = to; op.overwrite = overwrite;
    submit(std::move(op), "rename", ok);
    return true;
}

bool Copy(const String &from, const String &to, bool overwrite, bool *ok)
{
    Op op; op.kind = kOpCopy; op.path = from; op.path2 = to; op.overwrite = overwrite;
    submit(std::move(op), "copy", ok);
    return true;
}

} // namespace PspCard
} // namespace Common
} // namespace AGS

// every frame (platform/psp psp_frame_tick): commit deferred user files once the card is available again
extern "C" void psp_card_retry(void)
{
    using namespace AGS::Common::PspCard;
    if (pending.empty()) return;
    static unsigned last;
    const unsigned now = sceKernelGetSystemTimeLow();
    if (now - last < 500000u) return;
    last = now;
    if (!lr_card_ok()) return;
    run_pending(100000);
}

#endif // AGS_PLATFORM_OS_PSP
