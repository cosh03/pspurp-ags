//=============================================================================
//
// Adventure Game Studio (AGS)
//
// Copyright (C) 1999-2011 Chris Jones and 2011-2026 various contributors
// The full list of copyright holders can be found in the Copyright.txt
// file, which is part of this source code distribution.
//
// The AGS source code is provided under the Artistic License 2.0.
// A copy of this license can be found in the file License.txt and at
// https://opensource.org/license/artistic-2-0/
//
//=============================================================================
#include "util/filestream.h"
#include <stdexcept>
#include <stdio.h>
#include "platform/platform.h"
#include "util/stdio_compat.h"
#if AGS_PLATFORM_OS_PSP
#include <pspthreadman.h>
#endif

namespace AGS
{
namespace Common
{

FileStream::FFileCloseNotify FileStream::FileCloseNotify = nullptr;

#if AGS_PLATFORM_OS_PSP
extern "C" volatile unsigned psp_resume_gen; // bumped by the power callback on resume (platform/psp)
extern "C" void lr_printf(const char *key, const char *fmt, ...);

bool FileStream::Revive(bool force) const
{
    if (!_ownHandle || _cmode.IsEmpty() || (_workMode & kStream_Write) != 0)
        return false;
    if (!force && _pspGen == psp_resume_gen)
        return false;
    FileStream *self = const_cast<FileStream *>(this);
    if (self->_file) fclose(self->_file);
    self->_file = nullptr;
    for (int attempt = 0; attempt < 20 && !self->_file; ++attempt)
    {
        self->_file = ags_fopen(_path.GetCStr(), _cmode.GetCStr());
        if (!self->_file) sceKernelDelayThread(100000); // the memory stick may still be waking up
    }
    _pspGen = psp_resume_gen;
    if (!self->_file)
    {
        lr_printf("note", "reopen failed after resume: %s", _path.GetCStr());
        return false;
    }
    setvbuf(self->_file, nullptr, _IONBF, 0);
    ags_fseek(self->_file, (file_off_t)_pspPos, SEEK_SET);
    static int logged = 0;
    if (logged++ < 16) lr_printf("note", "reopened %s at %lld (%s)", _path.GetCStr(), (long long)_pspPos,
        force ? "read error" : "resume");
    return true;
}
#define PSP_REVIVE() Revive(false)
#else
#define PSP_REVIVE() ((void)0)
#endif

FileStream::FileStream(const String &file_name, FileOpenMode open_mode, StreamMode work_mode)
    : StreamBase()
    , _file(nullptr)
    , _openMode(open_mode)
    , _workMode(work_mode)
{
    Open(file_name, open_mode, work_mode);
}

FileStream::FileStream(FILE *file, bool own, StreamMode work_mode)
    : StreamBase()
    , _file(file)
    , _ownHandle(own)
{
    if (_file)
    {
        _openMode = kFile_Open;
        _workMode = static_cast<StreamMode>(work_mode | kStream_Seek);
    }
}

FileStream::~FileStream()
{
    Close();
}

bool FileStream::GetError() const
{
    if (!_file)
        return false;
    bool err = ferror(_file) != 0;
#if AGS_PLATFORM_OS_PSP
    if (err && Revive(true)) err = false; // a dead handle after sleep: reopened at the same position
#endif
    clearerr(_file);
    return err;
}

void FileStream::Close()
{
    if (_file && _ownHandle)
    {
        fclose(_file);
    }
    _file = nullptr;
    _ownHandle = false;
    if (FileCloseNotify)
    {
        CloseNotifyArgs args;
        args.Filepath = _path;
        args.WorkMode = _workMode;
        FileCloseNotify(args);
    }
    _openMode = kFile_None;
    _workMode = kStream_None;
}

bool FileStream::Flush()
{
    return fflush(_file) == 0;
}

bool FileStream::EOS() const
{
    return !_file || feof(_file) != 0;
}

soff_t FileStream::GetLength() const
{
    PSP_REVIVE();
    soff_t pos = (soff_t)ags_ftell(_file);
    ags_fseek(_file, 0, SEEK_END);
    soff_t end = (soff_t)ags_ftell(_file);
    ags_fseek(_file, pos, SEEK_SET);
    return end;
}

soff_t FileStream::GetPosition() const
{
#if AGS_PLATFORM_OS_PSP
    if (!_cmode.IsEmpty() && (_workMode & kStream_Write) == 0)
        return _pspPos;
#endif
    return static_cast<soff_t>(ags_ftell(_file));
}

size_t FileStream::Read(void *buffer, size_t size)
{
#if AGS_PLATFORM_OS_PSP
    PSP_REVIVE();
    size_t n = _file ? fread(buffer, sizeof(uint8_t), size, _file) : 0;
    if (n < size && (!_file || ferror(_file)) && Revive(true)) // dead handle: reopen once, read the rest
        n += fread((uint8_t *)buffer + n, sizeof(uint8_t), size - n, _file);
    _pspPos += n;
    return n;
#else
    return fread(buffer, sizeof(uint8_t), size, _file);
#endif
}

int32_t FileStream::ReadByte()
{
#if AGS_PLATFORM_OS_PSP
    uint8_t b;
    return Read(&b, 1) == 1 ? b : -1;
#else
    return fgetc(_file);
#endif
}

size_t FileStream::Write(const void *buffer, size_t size)
{
    return fwrite(buffer, sizeof(uint8_t), size, _file);
}

int32_t FileStream::WriteByte(uint8_t val)
{
    return fputc(val, _file);
}

soff_t FileStream::Seek(soff_t offset, StreamSeek origin)
{
    int stdclib_origin;
    switch (origin)
    {
    case kSeekBegin:    stdclib_origin = SEEK_SET; break;
    case kSeekCurrent:  stdclib_origin = SEEK_CUR; break;
    case kSeekEnd:      stdclib_origin = SEEK_END; break;
    default: return -1;
    }

#if AGS_PLATFORM_OS_PSP
    PSP_REVIVE();
    if (!_file) return -1;
    if (!_cmode.IsEmpty() && (_workMode & kStream_Write) == 0)
    {
        // read-only: own position bookkeeping (ftell on a dead handle fails)
        soff_t target = offset;
        if (origin == kSeekCurrent) target = _pspPos + offset;
        else if (origin == kSeekEnd)
        {
            if (ags_fseek(_file, (file_off_t)offset, SEEK_END) != 0 && !(Revive(true) &&
                ags_fseek(_file, (file_off_t)offset, SEEK_END) == 0))
                return -1;
            _pspPos = ags_ftell(_file);
            return _pspPos;
        }
        if (target < 0) return -1;
        if (ags_fseek(_file, (file_off_t)target, SEEK_SET) != 0 && !(Revive(true) &&
            ags_fseek(_file, (file_off_t)target, SEEK_SET) == 0))
            return -1;
        _pspPos = target;
        return _pspPos;
    }
#endif
    return (ags_fseek(_file, (file_off_t)offset, stdclib_origin) == 0) ?
        ags_ftell(_file) : -1;
}

void FileStream::Open(const String &file_name, FileOpenMode open_mode, StreamMode work_mode)
{
    String mode = File::GetCMode(open_mode, work_mode);
    if (mode.IsEmpty())
        throw std::runtime_error("Error determining open mode");
    _file = ags_fopen(file_name.GetCStr(), mode.GetCStr());
    if (_file == nullptr)
        throw std::runtime_error("Error opening file.");
#if AGS_PLATFORM_OS_PSP
    // every FileStream sits under a BufferedStream (8 KB); a second stdio buffer (1 KB on the PSP) split each
    // read into 1 KB sceIoRead calls, which are slow on the memory stick
    setvbuf(_file, nullptr, _IONBF, 0);
#endif
    _ownHandle = true;
#if AGS_PLATFORM_OS_PSP
    _cmode = mode;
    _pspPos = 0;
    _pspGen = psp_resume_gen;
#endif
    _path = file_name;
    _openMode = open_mode;
    _workMode = static_cast<StreamMode>(work_mode | kStream_Seek);
}

} // namespace Common
} // namespace AGS
