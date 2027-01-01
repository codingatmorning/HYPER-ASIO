#pragma once

#include <utility>

namespace hyperasio {

// The few things needed from a COM smart pointer, without ATL or WRL.
template <class T>
class ComPtr {
public:
    ComPtr() = default;
    ComPtr(ComPtr&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
    ComPtr& operator=(ComPtr&& o) noexcept {
        std::swap(p_, o.p_);
        return *this;
    }
    ~ComPtr() { reset(); }

    void reset() {
        if (T* p = std::exchange(p_, nullptr)) p->Release();
    }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** outPtr() {
        reset();
        return &p_;
    }
    void** out() { return reinterpret_cast<void**>(outPtr()); }

private:
    T* p_ = nullptr;
};

}  // namespace hyperasio
