#ifndef VMIA_TBB_SHIM_H
#define VMIA_TBB_SHIM_H

// Lightweight single-threaded oneTBB compatibility shim for VMIA native wasm32 C++17 guests
// (such as OrcaSlicer libslic3r). Provides blocked_range, parallel_for, parallel_reduce,
// task_arena, spin_mutex, and enumerable_thread_specific without pthread/atomics overhead.

#include <cstddef>
#include <utility>

namespace tbb {

template <typename Value>
class blocked_range {
    Value b_, e_;
    size_t grain_;
public:
    using const_iterator = Value;
    using size_type = size_t;
    blocked_range(Value begin, Value end, size_t grainsize = 1)
        : b_(begin), e_(end), grain_(grainsize) {}
    Value begin() const { return b_; }
    Value end() const { return e_; }
    size_t size() const { return static_cast<size_t>(e_ - b_); }
    bool empty() const { return !(b_ < e_); }
    size_t grainsize() const { return grain_; }
};

template <typename Range, typename Body>
void parallel_for(const Range &range, const Body &body) {
    if (!range.empty()) body(range);
}

template <typename Index, typename Func>
void parallel_for(Index first, Index last, const Func &f) {
    for (Index i = first; i < last; ++i) f(i);
}

template <typename Index, typename Func>
void parallel_for(Index first, Index last, Index step, const Func &f) {
    for (Index i = first; i < last; i += step) f(i);
}

template <typename Range, typename Value, typename RealBody, typename Reduction>
Value parallel_reduce(const Range &range, const Value &identity, const RealBody &body, const Reduction &) {
    return range.empty() ? identity : body(range, identity);
}

template <typename Range, typename Body>
void parallel_reduce(const Range &range, Body &body) {
    if (!range.empty()) body(range);
}

class task_arena {
public:
    static constexpr int automatic = -1;
    explicit task_arena(int = automatic, unsigned = 1) {}
    template <typename F> auto execute(F &&f) -> decltype(f()) { return f(); }
    int max_concurrency() const { return 1; }
};

class spin_mutex {
public:
    class scoped_lock {
    public:
        scoped_lock() = default;
        explicit scoped_lock(spin_mutex &) {}
        void acquire(spin_mutex &) {}
        void release() {}
    };
    void lock() {}
    void unlock() {}
};

template <typename T>
class enumerable_thread_specific {
    T val_;
public:
    enumerable_thread_specific() : val_() {}
    explicit enumerable_thread_specific(const T &v) : val_(v) {}
    T &local() { return val_; }
    const T &local() const { return val_; }
    T *begin() { return &val_; }
    T *end() { return &val_ + 1; }
    const T *begin() const { return &val_; }
    const T *end() const { return &val_ + 1; }
    size_t size() const { return 1; }
    void clear() { val_ = T(); }
};

namespace detail { namespace d1 {} }

} // namespace tbb

namespace oneapi {
namespace tbb = ::tbb;
}

#endif
