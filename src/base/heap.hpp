// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Memory of the engine. The DOM (nodes, attribute values, text, listener tables) lives in one LocalHeap of the main
// thread: size classes in 64 KiB blocks, so a page that makes and drops a million nodes does not fragment the process
// heap. Styles, layout boxes and the display list live in arenas that a pass resets as a whole.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

#include "mem/local_heap.hpp"

namespace webkit {

/// The heap of the DOM. Use it only on the main thread (the thread that runs the pages).
mem::LocalHeap& domHeap();

inline void* domAllocate(std::size_t bytes) { return domHeap().allocate(bytes); }
inline void domFree(void* p, std::size_t bytes) noexcept
{
    if (p)
        domHeap().deallocate(p, bytes);
}

template <class T, class... A>
T* domNew(A&&... args)
{
    void* p = domAllocate(sizeof(T));
    try {
        return ::new (p) T(std::forward<A>(args)...);
    } catch (...) {
        domFree(p, sizeof(T));
        throw;
    }
}

/// Destroy an object that domNew made. `bytes` is the size of the most derived type.
template <class T>
void domDelete(T* p, std::size_t bytes = sizeof(T)) noexcept
{
    if (!p)
        return;
    p->~T();
    domFree(p, bytes);
}

/// A vector in the DOM heap, for types that move with memcpy (pointers, atoms, DomString, PODs).
template <class T>
class HVec
{
public:
    HVec() = default;
    HVec(const HVec&) = delete;
    HVec& operator=(const HVec&) = delete;
    HVec(HVec&& o) noexcept : data_(o.data_), size_(o.size_), cap_(o.cap_) { o.data_ = nullptr, o.size_ = o.cap_ = 0; }
    HVec& operator=(HVec&& o) noexcept
    {
        if (this != &o) {
            clear();
            release();
            data_ = o.data_, size_ = o.size_, cap_ = o.cap_;
            o.data_ = nullptr, o.size_ = o.cap_ = 0;
        }
        return *this;
    }
    ~HVec()
    {
        clear();
        release();
    }

    std::uint32_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    T* begin() noexcept { return data_; }
    T* end() noexcept { return data_ + size_; }
    const T* begin() const noexcept { return data_; }
    const T* end() const noexcept { return data_ + size_; }
    T& operator[](std::uint32_t i) noexcept { return data_[i]; }
    const T& operator[](std::uint32_t i) const noexcept { return data_[i]; }
    T& back() noexcept { return data_[size_ - 1]; }

    template <class... A>
    T& emplace(A&&... args)
    {
        if (size_ == cap_)
            grow();
        T* p = ::new (data_ + size_) T(std::forward<A>(args)...);
        ++size_;
        return *p;
    }
    void push(const T& v) { emplace(v); }
    void erase(std::uint32_t i) noexcept
    {
        data_[i].~T();
        std::memmove(static_cast<void*>(data_ + i), data_ + i + 1, (size_ - i - 1) * sizeof(T));
        --size_;
    }
    void insert(std::uint32_t i, T&& v)
    {
        if (size_ == cap_)
            grow();
        std::memmove(static_cast<void*>(data_ + i + 1), data_ + i, (size_ - i) * sizeof(T));
        ::new (data_ + i) T(std::move(v));
        ++size_;
    }
    void pop() noexcept { data_[--size_].~T(); }
    void clear() noexcept
    {
        for (std::uint32_t i = 0; i < size_; ++i)
            data_[i].~T();
        size_ = 0;
    }

private:
    void grow()
    {
        const std::uint32_t cap = cap_ ? cap_ * 2 : 4;
        T* data = static_cast<T*>(domAllocate(cap * sizeof(T)));
        if (size_)
            std::memcpy(static_cast<void*>(data), data_, size_ * sizeof(T));
        release();
        data_ = data;
        cap_ = cap;
    }
    void release() noexcept
    {
        domFree(data_, cap_ * sizeof(T));
        data_ = nullptr;
        cap_ = 0;
    }

    T* data_ = nullptr;
    std::uint32_t size_ = 0;
    std::uint32_t cap_ = 0;
};

}  // namespace webkit
