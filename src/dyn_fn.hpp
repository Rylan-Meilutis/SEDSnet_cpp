// C++ home of Rust's borrowed trait-object callbacks (`&mut dyn FnMut(A) -> R`,
// `&dyn Fn(A) -> R`): a non-owning, non-allocating callable reference that
// works without exceptions or RTTI (unlike `std::function`). The referenced
// callable must outlive the `DynFnMut`, exactly as the Rust borrow does.
#pragma once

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

}  // namespace sedsnet
