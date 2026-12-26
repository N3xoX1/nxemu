// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/file_sys/errors.h"
#include "core/file_sys/fs_file.h"
#include "core/file_sys/fs_operate_range.h"
#include "core/hle/result.h"
#include "yuzu_common/logging/log.h"
#include <nxemu-module-spec/system_loader.h>
#include <yuzu_common/fs/filesystem_interfaces.h>
#include <common/overflow.h>
#include <yuzu_common/assert_format.h>

namespace FileSys::Fsa
{

class IFile {
public:
    explicit IFile(IVirtualFilePtr && backend_) : 
        backend(std::move(backend_)) 
    {
    }
    
    virtual ~IFile() 
    {
    }

    Result Read(size_t* out, int64_t offset, void* buffer, size_t size, const ReadOption& option)
    {
        // Check that we have an output pointer
        R_UNLESS(out != nullptr, ResultNullptrArgument);

        // If we have nothing to read, just succeed
        if (size == 0)
        {
            *out = 0;
            R_SUCCEED();
        }

        // Check that the read is valid
        R_UNLESS(buffer != nullptr, ResultNullptrArgument);
        R_UNLESS(offset >= 0, ResultOutOfRange);
        R_UNLESS(Common::CanAddWithoutOverflow<int64_t>(offset, size), ResultOutOfRange);

        // Do the read
        R_RETURN(this->DoRead(out, offset, buffer, size, option));
    }

    Result Read(size_t* out, int64_t offset, void* buffer, size_t size)
    {
        R_RETURN(this->Read(out, offset, buffer, size, ReadOption::None));
    }

    Result GetSize(int64_t* out)
    {
        R_UNLESS(out != nullptr, ResultNullptrArgument);
        R_RETURN(this->DoGetSize(out));
    }

    Result Flush()
    {
        R_RETURN(this->DoFlush());
    }

    Result Write(int64_t offset, const void* buffer, size_t size, const WriteOption& option)
    {
        // Handle the zero-size case
        if (size == 0)
        {
            if (option.HasFlushFlag())
            {
                R_TRY(this->Flush());
            }
            R_SUCCEED();
        }

        // Check the write is valid
        R_UNLESS(buffer != nullptr, ResultNullptrArgument);
        R_UNLESS(offset >= 0, ResultOutOfRange);
        R_UNLESS(Common::CanAddWithoutOverflow<int64_t>(offset, size), ResultOutOfRange);

        R_RETURN(this->DoWrite(offset, buffer, size, option));
    }

    Result SetSize(int64_t size) 
    {
        R_UNLESS(size >= 0, ResultOutOfRange);
        R_RETURN(this->DoSetSize(size));
    }
protected:

private:
    Result DoRead(size_t * out, int64_t offset, void * buffer, size_t size, const ReadOption & option)
    {
        const uint64_t read_size = backend->ReadBytes(static_cast<uint8_t *>(buffer), size, offset);
        *out = read_size;

        R_SUCCEED();
    }

    Result DoGetSize(int64_t * out)
    {
        *out = backend->GetSize();
        R_SUCCEED();
    }

    Result DoFlush()
    {
        R_UNLESS(backend->Flush(), ResultUnknown);
        R_SUCCEED();
    }

    Result DoWrite(int64_t offset, const void * buffer, size_t size, const WriteOption & option)
    {
        const std::size_t written = backend->WriteBytes(static_cast<const uint8_t *>(buffer), size, offset);
        if (written != size)
        {
            LOG_ERROR(Service_FS, "Could not write all bytes to file (requested={:016X}, actual={:016X})", size, written);
            R_THROW(ResultUsableSpaceNotEnough);
        }
        if (option.HasFlushFlag())
        {
            R_TRY(this->DoFlush());
        }
        R_SUCCEED();
    }

    Result DoSetSize(int64_t size)
    {
        const uint64_t old_size = backend->GetSize();
        if (!backend->Resize(size))
        {
            R_UNLESS(static_cast<uint64_t>(size) <= old_size, ResultUsableSpaceNotEnough);
            R_THROW(ResultUnknown);
        }
        R_SUCCEED();
    }

    IVirtualFilePtr backend;
};

} // namespace FileSys::Fsa
