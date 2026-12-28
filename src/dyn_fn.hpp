// C++ homes of Rust's trait-object callbacks, both usable without
// exceptions or RTTI (unlike `std::function`):
//
// - `DynFnMut<R(A...)>`: borrowed `&mut dyn FnMut(A) -> R` / `&dyn Fn(A) -> R`
//   (and `impl FnMut`/`impl FnOnce` parameters): a non-owning,
//   non-allocating callable reference. The referenced callable must outlive
//   the `DynFnMut`, exactly as the Rust borrow does.
// - `ArcFn<R(A...)>`: owned, shared `Arc<dyn Fn(A) -> R + Send + Sync>` (and
//   `Box<dyn Fn ...>`): reference-counted type erasure. Copies share the one
//   callable, like `Arc::clone`; `ptr_eq` is `Arc::ptr_eq`.
#pragma once

#include <memory>
#include <type_traits>
#include <utility>

namespace sedsnet {

template <class Sig>
class DynFnMut;

template <class R, class... Args>
class DynFnMut<R(Args...)> {
public:
    template <class F, std::enable_if_t<!std::is_same_v<std::decay_t<F>, DynFnMut>, int> = 0>
    DynFnMut(F&& f)  // NOLINT(google-explicit-constructor)
        : obj_(const_cast<void*>(static_cast<const void*>(std::addressof(f)))),
          call_([](void* obj, Args... args) -> R {
              return (*static_cast<std::remove_reference_t<F>*>(obj))(std::forward<Args>(args)...);
          }) {}

    R operator()(Args... args) const { return call_(obj_, std::forward<Args>(args)...); }

private:
    void* obj_;
    R (*call_)(void*, Args...);
};

template <class Sig>
class ArcFn;

template <class R, class... Args>
class ArcFn<R(Args...)> {
public:
    ArcFn() = default;

    template <class F, std::enable_if_t<!std::is_same_v<std::decay_t<F>, ArcFn> &&
                                            std::is_invocable_r_v<R, const std::decay_t<F>&, Args...>,
                                        int> = 0>
    ArcFn(F&& f)  // NOLINT(google-explicit-constructor)
        : obj_(std::make_shared<std::decay_t<F>>(std::forward<F>(f))),
          call_([](const void* obj, Args... args) -> R {
              return (*static_cast<const std::decay_t<F>*>(obj))(std::forward<Args>(args)...);
          }) {}

    /// Whether a callable is held (a default-constructed `ArcFn` is empty).
    explicit operator bool() const { return call_ != nullptr; }

    /// Calls the shared callable. Calling an empty `ArcFn` aborts.
    R operator()(Args... args) const { return call_(obj_.get(), std::forward<Args>(args)...); }

    /// `Arc::ptr_eq`: both share the same callable.
    bool ptr_eq(const ArcFn& other) const { return obj_ == other.obj_; }

private:
    std::shared_ptr<const void> obj_;
    R (*call_)(const void*, Args...) = nullptr;
};

}  // namespace sedsnet
