#pragma once

#include "platform/platform.hpp"

#include <memory>
#include <new>

namespace fastlog {

// thread local, no allocation per file. 64-byte aligned.
// don't hold on to it across parallel_for, the caller runs tasks while waiting
// and they use the same buffer
inline char* thread_read_buffer() {
    struct Deleter {
        void operator()(char* p) const { ::operator delete[](p, std::align_val_t{64}); }
    };
    thread_local std::unique_ptr<char[], Deleter> buf(
        static_cast<char*>(::operator new[](platform::kReadBlockBytes, std::align_val_t{64})));
    return buf.get();
}

} // namespace fastlog
