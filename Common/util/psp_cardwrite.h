//=============================================================================
//
// PSP card-write safety for the engine's user files (saves, config, script File.Open writes).
//
// HW 2026-12-04: the PSP FAT driver corrupts the Memory Stick when two handles write at once, when a write runs
// across sleep, or when free user memory is ~1 MB. Every write-mode file stream on the PSP is a RAM stream (read,
// write, seek and overwrite: the save writer patches header offsets); on close the whole file is committed in one
// go under the card locks of platform/psp/psp_lastrun.c (lr_card_begin / lr_card_end): written to a temporary file
// in the same folder, then renamed over the old one. When the card is not available (asleep, below the memory
// floor, lock busy) the file waits in an ordered pending list and psp_card_retry (called every frame) commits it
// later; deletes / renames / copies of user files are queued behind pending writes the same way. A pending write
// replaces an older pending write of the same path (latest wins); nothing is dropped silently: a file that is
// finally written, or that fails, is logged to lastrun.log (outside the lock). Reads, IsFile and GetFileSize see
// the pending state.
//
//=============================================================================
#ifndef __AGS_CN_UTIL__PSP_CARDWRITE_H
#define __AGS_CN_UTIL__PSP_CARDWRITE_H

#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP
#include <memory>
#include "util/file.h"
#include "util/stream.h"

namespace AGS
{
namespace Common
{
namespace PspCard
{
    // a write-mode file stream (RAM, committed on close); nullptr if the file can't be opened (kFile_Open of a
    // missing file) or the RAM can't be had
    std::unique_ptr<StreamBase> OpenWrite(const String &filename, FileOpenMode open_mode, StreamMode work_mode);
    // a read stream over a pending write of this path; *handled = false when nothing is pending for it
    // (*handled = true and nullptr: the file is pending deletion / was renamed away)
    std::unique_ptr<StreamBase> OpenPendingRead(const String &filename, bool *handled);
    // 1 exists, 0 gone, -1 nothing pending (ask the card); size of a pending write in *size
    int  PendingState(const String &filename, soff_t *size);
    // user file operations: done now under the card locks, or queued (then true is returned)
    bool Delete(const String &filename, bool *ok);
    bool Rename(const String &from, const String &to, bool overwrite, bool *ok);
    bool Copy(const String &from, const String &to, bool overwrite, bool *ok);
} // namespace PspCard
} // namespace Common
} // namespace AGS

#endif // AGS_PLATFORM_OS_PSP
#endif // __AGS_CN_UTIL__PSP_CARDWRITE_H
