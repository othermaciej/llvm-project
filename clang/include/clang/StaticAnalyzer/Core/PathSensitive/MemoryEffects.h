//===- MemoryEffects.h - Declarative region invalidation --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Defines MemoryEffects, which describes what an operation does to memory and
// derives the corresponding InvalidationRequest from that.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_STATICANALYZER_CORE_PATHSENSITIVE_MEMORYEFFECTS_H
#define LLVM_CLANG_STATICANALYZER_CORE_PATHSENSITIVE_MEMORYEFFECTS_H

#include "clang/StaticAnalyzer/Core/PathSensitive/InvalidationRequest.h"
#include "llvm/ADT/SmallPtrSet.h"
#include <optional>

namespace clang {
namespace ento {

/// Describes what an operation does to memory, for operations the analyzer
/// does not model precisely.
///
/// \code
///   State = MemoryEffects::forCall(Call, C.blockCount())
///               .overwrites(Call.getArgSVal(0))
///               .apply(State);
/// \endcode
///
/// Each effect implies the invalidation traits and the pointer escape that
/// go with it, so the call sites do not have to spell them out.
/// For invalidations that do not fit these effects, use InvalidationRequest.
///
/// All the effects of one MemoryEffects must agree on whether pointers escape,
/// because the escape is reported for the invalidation as a whole.
/// They also must not both keep and change the contents of the same object,
/// because the store keeps contents per object; e.g. copiesFrom(&S.A) and
/// escapes(&S.B) would leave S unchanged.
class MemoryEffects {
public:
  /// Effects of the operation at \p Elem, conjuring symbols with \p Count in
  /// \p SF.
  MemoryEffects(ConstCFGElementRef Elem, unsigned Count, const StackFrame *SF)
      : Req(Elem, Count, SF) {}

  /// Effects of \p Call; see InvalidationRequest::forCall().
  static MemoryEffects forCall(const CallEvent &Call, unsigned Count) {
    return MemoryEffects(InvalidationRequest::forCall(Call, Count));
  }

  /// The object that \p V points to (its base region) gets unknown contents.
  MemoryEffects &overwrites(SVal V);
  MemoryEffects &overwrites(const MemRegion *R) {
    return overwrites(loc::MemRegionVal(R));
  }

  /// Only the region \p R gets unknown contents, not the object it is part of.
  MemoryEffects &overwritesOnly(const MemRegion *R);

  /// The memory that \p V points to is exposed to code the analyzer does not
  /// see: its object gets unknown contents, and the pointers reachable from
  /// it escape.
  MemoryEffects &escapes(SVal V);
  MemoryEffects &escapes(const MemRegion *R) {
    return escapes(loc::MemRegionVal(R));
  }

  /// The contents of \p R are copied to where the analyzer cannot follow them:
  /// the contents of its object stay the same, but the pointers stored in it
  /// escape. If \p R is a SymbolicRegion, the escape of its symbol is not
  /// reported.
  MemoryEffects &copiesFrom(const MemRegion *R);

  /// Performs the invalidation on \p State.
  [[nodiscard]] ProgramStateRef apply(ProgramStateRef State) const;

private:
  explicit MemoryEffects(InvalidationRequest Req) : Req(std::move(Req)) {}

  /// Records whether an effect lets the pointers escape.
  void setEscapes(bool E);

  /// Records that the contents of the object rooted at \p Root change or stay
  /// the same, to catch effects that disagree on it.
  void noteChanged(const MemRegion *Root);
  void noteKept(const MemRegion *Root);

  InvalidationRequest Req;
  std::optional<bool> Escapes;
  llvm::SmallPtrSet<const MemRegion *, 4> ChangedRoots;
  llvm::SmallPtrSet<const MemRegion *, 4> KeptRoots;
};

} // namespace ento
} // namespace clang

#endif // LLVM_CLANG_STATICANALYZER_CORE_PATHSENSITIVE_MEMORYEFFECTS_H
