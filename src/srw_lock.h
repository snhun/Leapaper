#pragma once
#include <windows.h>

namespace leapaper {

class SrwLock {
public:
    constexpr SrwLock() noexcept = default;
    SrwLock(const SrwLock&) = delete;
    SrwLock& operator=(const SrwLock&) = delete;

    void Lock() noexcept { AcquireSRWLockExclusive(&_lock); }
    void Unlock() noexcept { ReleaseSRWLockExclusive(&_lock); }

private:
    SRWLOCK _lock = SRWLOCK_INIT;
};

class SrwLockGuard {
public:
    explicit SrwLockGuard(SrwLock& lock) noexcept : _lock(lock) { _lock.Lock(); }
    ~SrwLockGuard() noexcept { _lock.Unlock(); }
    SrwLockGuard(const SrwLockGuard&) = delete;
    SrwLockGuard& operator=(const SrwLockGuard&) = delete;

private:
    SrwLock& _lock;
};

} // namespace leapaper
