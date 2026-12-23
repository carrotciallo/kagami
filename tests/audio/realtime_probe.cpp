// SPDX-License-Identifier: Apache-2.0
#include "realtime_probe.hpp"

#include <cstdlib> // defines __GLIBC__

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) // GCC
#define KAGAMI_SANITIZED
#elif defined(__has_feature) // Clang
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define KAGAMI_SANITIZED
#endif
#endif

#if defined(__GLIBC__) && !defined(KAGAMI_SANITIZED)
#define KAGAMI_INTERPOSED
#include <dlfcn.h>
#include <pthread.h>
#endif

namespace kagami::audio::test {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): C functions count into them.
[[maybe_unused]] thread_local bool watching = false;
thread_local std::uint32_t counted = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

#ifdef KAGAMI_INTERPOSED
void count() noexcept {
    counted += watching ? 1 : 0;
}

/// The definition that the one in this file hides.
template <typename Function>
Function* hidden(const char* name) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): dlsym result
    return reinterpret_cast<Function*>(dlsym(RTLD_NEXT, name));
}
#endif

} // namespace

RealtimeProbe::RealtimeProbe() noexcept {
    counted = 0;
    watching = true;
}
RealtimeProbe::~RealtimeProbe() {
    watching = false;
}
std::uint32_t RealtimeProbe::calls() noexcept {
    return counted;
}
bool RealtimeProbe::supported() noexcept {
#ifdef KAGAMI_INTERPOSED
    return true;
#else
    return false;
#endif
}

} // namespace kagami::audio::test

#ifdef KAGAMI_INTERPOSED
// operator new ends in malloc or aligned_alloc.
// NOLINTBEGIN(readability-inconsistent-declaration-parameter-name): glibc's names are reserved.
extern "C" {
void* malloc(std::size_t size) noexcept {
    static auto* const next = kagami::audio::test::hidden<void*(std::size_t)>("malloc");
    kagami::audio::test::count();
    return next(size);
}
void* calloc(std::size_t count, std::size_t size) noexcept {
    static auto* const next =
        kagami::audio::test::hidden<void*(std::size_t, std::size_t)>("calloc");
    kagami::audio::test::count();
    return next(count, size);
}
void* realloc(void* block, std::size_t size) noexcept {
    static auto* const next = kagami::audio::test::hidden<void*(void*, std::size_t)>("realloc");
    kagami::audio::test::count();
    return next(block, size);
}
void* aligned_alloc(std::size_t alignment, std::size_t size) noexcept {
    static auto* const next =
        kagami::audio::test::hidden<void*(std::size_t, std::size_t)>("aligned_alloc");
    kagami::audio::test::count();
    return next(alignment, size);
}
int posix_memalign(void** block, std::size_t alignment, std::size_t size) noexcept {
    static auto* const next =
        kagami::audio::test::hidden<int(void**, std::size_t, std::size_t)>("posix_memalign");
    kagami::audio::test::count();
    return next(block, alignment, size);
}
void free(void* block) noexcept {
    static auto* const next = kagami::audio::test::hidden<void(void*)>("free");
    kagami::audio::test::count();
    next(block);
}
int pthread_mutex_lock(pthread_mutex_t* mutex) noexcept {
    static auto* const next =
        kagami::audio::test::hidden<int(pthread_mutex_t*)>("pthread_mutex_lock");
    kagami::audio::test::count();
    return next(mutex);
}
}
// NOLINTEND(readability-inconsistent-declaration-parameter-name)
#endif
