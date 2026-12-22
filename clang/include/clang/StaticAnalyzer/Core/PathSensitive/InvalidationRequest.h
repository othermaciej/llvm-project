//===- InvalidationRequest.h - Describes a region invalidation --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Defines InvalidationRequest, a named description of a region invalidation:
// which memory gets unknown contents, and which side effects the invalidation
// has on the globals and on the checker callbacks.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_STATICANALYZER_CORE_PATHSENSITIVE_INVALIDATIONREQUEST_H
#define LLVM_CLANG_STATICANALYZER_CORE_PATHSENSITIVE_INVALIDATIONREQUEST_H

#include "clang/Analysis/CFG.h"
#include "clang/StaticAnalyzer/Core/PathSensitive/MemRegion.h"
#include "clang/StaticAnalyzer/Core/PathSensitive/ProgramState_Fwd.h"
#include "clang/StaticAnalyzer/Core/PathSensitive/SVals.h"
#include "llvm/ADT/SmallVector.h"

namespace clang {
class StackFrame;

namespace ento {
class CallEvent;

/// Describes a region invalidation.
///
/// The contents of the invalidated regions become unknown: they are bound to
/// fresh conjured symbols. By default, an invalidated region widens to its
/// base region, nothing else changes, and no checker learns about escaped
/// pointers. Every other behavior has to be asked for by name:
///
/// \code
///   State = InvalidationRequest::forCall(Call, C.blockCount())
///               .invalidate(Buffer)
///               .doNotInvalidateSuperRegion(BufferRegion)
///               .apply(State);
/// \endcode
///
/// Unlike ProgramState::invalidateRegions(), which derives three distinct
/// behaviors from a single CallEvent argument, the request names each of them:
/// invalidateGlobalsVisibleToCall(), withEscape(Escape::ThroughCallArguments),
/// and passCallToRegionChanges().
class InvalidationRequest {
public:
  /// How the escape of the pointers reachable from the invalidated regions is
  /// reported to the checkers.
  enum class Escape {
    /// The checkers are not notified.
    None,
    /// The pointers were exposed to code the analyzer does not see
    /// (PSK_EscapeOther).
    ToUnknownCode,
    /// The pointers were passed to the call, directly or through other
    /// pointers (PSK_DirectEscapeOnCall, PSK_IndirectEscapeOnCall).
    /// Requires a call; see forCall().
    ThroughCallArguments,
  };

  /// An invalidation conjuring symbols for \p Elem with \p Count in \p SF.
  InvalidationRequest(ConstCFGElementRef Elem, unsigned Count,
                      const StackFrame *SF)
      : Elem(Elem), Count(Count), SF(SF) {}

  /// An invalidation that happens because of \p Call.
  /// The symbols are conjured for the call, in the caller's stack frame.
  /// This alone does not imply any call-specific side effect.
  static InvalidationRequest forCall(const CallEvent &Call, unsigned Count);

  /// \name Memory to invalidate.
  /// @{
  InvalidationRequest &invalidate(SVal V) {
    Values.push_back(V);
    return *this;
  }
  InvalidationRequest &invalidate(ArrayRef<SVal> Vs) {
    Values.append(Vs.begin(), Vs.end());
    return *this;
  }
  InvalidationRequest &invalidate(const MemRegion *R);
  /// @}

  /// \name Exceptions to the default handling of particular regions.
  /// @{

  /// The contents of \p R do not change, but the pointers reachable from it
  /// still escape, reported as const pointer escapes.
  /// The store decides this per invalidated cluster, which is keyed by the
  /// base region, so this has no effect unless \p R is a base region or is
  /// marked with doNotInvalidateSuperRegion().
  InvalidationRequest &keepContents(const MemRegion *R) {
    return addTrait(R, RegionAndSymbolInvalidationTraits::TK_PreserveContents);
  }

  /// The escape of the symbol of \p R is not reported to the checkers.
  /// The checkers filter the escaped symbols, not regions, so this has no
  /// effect unless \p R is a SymbolicRegion.
  InvalidationRequest &suppressEscape(const MemRegion *R) {
    return addTrait(R, RegionAndSymbolInvalidationTraits::TK_SuppressEscape);
  }
  /// The escape of \p Sym is not reported to the checkers.
  InvalidationRequest &suppressEscape(SymbolRef Sym) {
    Traits.setTrait(Sym, RegionAndSymbolInvalidationTraits::TK_SuppressEscape);
    return *this;
  }

  /// Only \p R is invalidated, not the base region it is part of.
  InvalidationRequest &doNotInvalidateSuperRegion(const MemRegion *R) {
    return addTrait(
        R, RegionAndSymbolInvalidationTraits::TK_DoNotInvalidateSuperRegion);
  }

  /// Every region in the memory space \p MS is invalidated.
  InvalidationRequest &invalidateEntireMemSpace(const MemSpaceRegion *MS) {
    return addTrait(MS, RegionAndSymbolInvalidationTraits::TK_EntireMemSpace);
  }

  /// The traits computed so far, for code that sets them generically, like
  /// CallEvent::getExtraInvalidatedValues().
  RegionAndSymbolInvalidationTraits &traits() { return Traits; }
  /// @}

  /// \name Side effects.
  /// @{

  /// Reports the escape of the pointers reachable from the invalidated regions
  /// as \p E.
  InvalidationRequest &withEscape(Escape E);

  /// Also invalidates the globals the call may change: all of them, or only
  /// the ones declared in system headers if the callee is in a system header.
  /// Requires a call; see forCall().
  InvalidationRequest &invalidateGlobalsVisibleToCall();

  /// Passes the call to the checkRegionChanges callbacks, which may treat
  /// the changes differently then (e.g. MoveChecker).
  /// Requires a call; see forCall().
  InvalidationRequest &passCallToRegionChanges();
  /// @}

  /// Performs the invalidation on \p State.
  [[nodiscard]] ProgramStateRef apply(ProgramStateRef State) const;

private:
  friend class ProgramState;

  InvalidationRequest &
  addTrait(const MemRegion *R,
           RegionAndSymbolInvalidationTraits::InvalidationKinds K) {
    Traits.setTrait(R, K);
    return *this;
  }

  SmallVector<SVal, 8> Values;
  RegionAndSymbolInvalidationTraits Traits;
  ConstCFGElementRef Elem;
  unsigned Count;
  const StackFrame *SF;
  const CallEvent *Call = nullptr;
  Escape EscapeKind = Escape::None;
  bool InvalidateGlobals = false;
  bool PassCallToRegionChanges = false;
};

} // namespace ento
} // namespace clang

#endif // LLVM_CLANG_STATICANALYZER_CORE_PATHSENSITIVE_INVALIDATIONREQUEST_H
