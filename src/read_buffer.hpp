#pragma once

#include "platform/platform.hpp"

#include <memory>
#include <new>

namespace fastlog {

// Thread-local, reused read buffer of platform::kReadBlockBytes: no
// allocation per file, which matters for directory scans with thousands of
// small files. 64-byte aligned.
//
// Rule for callers: don't hold on to its contents across a
// ThreadPool::parallel_for call -- the calling thread helps run queued
// tasks while it waits, and those tasks use this same buffer.
inline char* thread_read_buffer() {
    struct Deleter {
        void operator()(char* p) const { ::operator delete[](p, std::align_val_t{64}); }
    };
    thread_local std::unique_ptr<char[], Deleter> buf(
        static_cast<char*>(::operator new[](platform::kReadBlockBytes, std::align_val_t{64})));
    return buf.get();
}

} // namespace fastlog
