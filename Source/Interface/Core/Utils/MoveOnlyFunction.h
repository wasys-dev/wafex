// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/AllocatorHooks.h>

#include <exception>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

namespace fextl {

/**
 * Equivalent to std::move_only_function but uses FEXCore::Allocator routines
 * for non-function pointers.
 */
template<typename F, void* (*Alloc)(size_t, size_t) = ::FEXCore::Allocator::aligned_alloc, void (*Dealloc)(void*) = ::FEXCore::Allocator::aligned_free>
class move_only_function;

template<typename R, typename... Args, void* (*Alloc)(size_t, size_t), void (*Dealloc)(void*)>
class move_only_function<R(Args...), Alloc, Dealloc> {
  using FunctionPointer = R (*)(Args...);
  using InvokeFunction = R (*)(void*, Args...);
  using DestroyFunction = void (*)(void*);

  template<typename F>
  static consteval bool IsDirectFunctionPointer() {
    using Callable = std::remove_cvref_t<F>;
    if constexpr (std::is_function_v<Callable> ||
                  (std::is_pointer_v<Callable> && std::is_function_v<std::remove_pointer_t<Callable>>)) {
      return std::is_convertible_v<F, FunctionPointer>;
    } else {
      return false;
    }
  }

  template<typename F>
  static consteval bool IsNothrowDirectConstruction() {
    if constexpr (IsDirectFunctionPointer<F>()) {
      return std::is_nothrow_convertible_v<F&&, FunctionPointer>;
    } else {
      return false;
    }
  }

public:
  template<typename F>
  requires(!std::is_same_v<std::remove_cvref_t<F>, move_only_function> && std::is_invocable_r_v<R, F, Args...>)
  move_only_function(F&& f) noexcept(IsNothrowDirectConstruction<F>()) {
    if constexpr (IsDirectFunctionPointer<F>()) {
      // Only function pointers and references to functions with a compatible
      // signature bypass allocator-owned callable storage.
      function_pointer = static_cast<FunctionPointer>(std::forward<F>(f));
    } else {
      using Callable = std::remove_cvref_t<F>;
      void* AllocatedStorage = Alloc(alignof(Callable), sizeof(Callable));
      if (AllocatedStorage == nullptr) {
        AllocationFailure();
      }

      struct AllocationGuard {
        void* Storage;
        void (*Release)(void*);

        ~AllocationGuard() {
          if (Storage != nullptr) {
            Release(Storage);
          }
        }
      } Guard {AllocatedStorage, Dealloc};

      ::new (AllocatedStorage) Callable(std::forward<F>(f));
      storage = AllocatedStorage;
      invoke = [](void* Object, Args... CallArgs) -> R {
        if constexpr (std::is_void_v<R>) {
          std::invoke(*static_cast<Callable*>(Object), std::forward<Args>(CallArgs)...);
        } else {
          return std::invoke(*static_cast<Callable*>(Object), std::forward<Args>(CallArgs)...);
        }
      };
      if constexpr (!std::is_trivially_destructible_v<Callable>) {
        destroy = [](void* Object) {
          static_cast<Callable*>(Object)->~Callable();
        };
      }
      Guard.Storage = nullptr;
    }
  }

  move_only_function() noexcept {}
  move_only_function(std::nullptr_t) noexcept {}
  move_only_function(const move_only_function&) = delete;
  move_only_function(move_only_function&& other) noexcept {
    *this = std::move(other);
  }

  move_only_function& operator=(move_only_function&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    Reset();
    function_pointer = std::exchange(other.function_pointer, nullptr);
    invoke = std::exchange(other.invoke, nullptr);
    destroy = std::exchange(other.destroy, nullptr);
    storage = std::exchange(other.storage, nullptr);
    return *this;
  }

  ~move_only_function() {
    Reset();
  }

  R operator()(Args... args) const {
    if (function_pointer != nullptr) {
      return function_pointer(std::forward<Args>(args)...);
    }
    if (invoke != nullptr) {
      return invoke(storage, std::forward<Args>(args)...);
    }
    EmptyCall();
  }

  explicit operator bool() const noexcept {
    return function_pointer != nullptr || invoke != nullptr;
  }

private:
  [[noreturn]] static void AllocationFailure() {
#if defined(__cpp_exceptions)
    throw std::bad_alloc {};
#else
    std::terminate();
#endif
  }

  [[noreturn]] static void EmptyCall() {
#if defined(__cpp_exceptions)
    throw std::bad_function_call {};
#else
    std::terminate();
#endif
  }

  void Reset() {
    void* OldStorage = std::exchange(storage, nullptr);
    DestroyFunction OldDestroy = std::exchange(destroy, nullptr);
    function_pointer = nullptr;
    invoke = nullptr;

    if (OldDestroy != nullptr) {
      OldDestroy(OldStorage);
    }
    if (OldStorage != nullptr) {
      Dealloc(OldStorage);
    }
  }

  FunctionPointer function_pointer = nullptr;
  InvokeFunction invoke = nullptr;
  DestroyFunction destroy = nullptr;
  void* storage = nullptr;
};
} // namespace fextl
