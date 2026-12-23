//=======- ASTUtils.cpp ------------------------------------------*- C++ -*-==//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ASTUtils.h"
#include "PtrTypesSemantics.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprObjC.h"
#include "clang/AST/ParentMapContext.h"
#include "clang/AST/StmtVisitor.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include <optional>
#include <utility>

namespace clang {

bool isSafePtr(clang::CXXRecordDecl *Decl) {
  return isRefCounted(Decl) || isCheckedPtr(Decl);
}

static bool tryToFindPtrOriginImpl(
    const Expr *E, bool StopAtFirstRefCountedObj, bool FollowLifetimeBound,
    std::function<bool(const clang::CXXRecordDecl *)> isSafePtr,
    std::function<bool(const clang::QualType)> isSafePtrType,
    std::function<bool(const clang::Decl *)> isSafeGlobalDecl,
    std::function<bool(const clang::Expr *, bool /*IsSafe*/,
                       bool /*OriginDependsOnFullExpressionTemporary*/,
                       bool /*PtrIsLifetimeBoundToOrigin*/)>
        callback,
    bool OriginDependsOnFullExpressionTemporary,
    bool PtrIsLifetimeBoundToOrigin);

namespace {

bool isStdViewType(QualType T) {
  return !T.isNull() &&
         isStdView(T.getNonReferenceType()->getAsCXXRecordDecl());
}

void appendPresumedBorrowSources(
    const FunctionDecl *Callee, ArrayRef<const Expr *> Args,
    SmallVectorImpl<const Expr *> &LifetimeBoundArgs) {
  for (unsigned I = 0; I < Args.size(); ++I) {
    QualType ParamType;
    if (Callee && I < Callee->getNumParams())
      ParamType = Callee->getParamDecl(I)->getType();
    QualType ArgType = Args[I]->getType();
    if ((!ParamType.isNull() && ParamType->isReferenceType()) ||
        (!ArgType.isNull() && isView(ArgType)))
      LifetimeBoundArgs.push_back(Args[I]);
  }
}

/// Collects the entries of \p Args that \p Callee declares
/// [[clang::lifetimebound]].
void findLifetimeBoundArgs(const FunctionDecl *Callee,
                           ArrayRef<const Expr *> Args,
                           SmallVectorImpl<const Expr *> &LifetimeBoundArgs) {
  if (!Callee)
    return;
  const FunctionDecl *Canon =
      lifetimes::getDeclWithMergedLifetimeBoundAttrs(Callee);
  unsigned Count = std::min<unsigned>(Canon->getNumParams(), Args.size());
  for (unsigned I = 0; I < Count; ++I) {
    if (Canon->getParamDecl(I)->hasAttr<LifetimeBoundAttr>())
      LifetimeBoundArgs.push_back(Args[I]);
  }
}

/// Collects the arguments that \p Construct declares [[clang::lifetimebound]].
/// Absent annotations, a std view constructor is treated as if libc++ had
/// annotated it.
void findLifetimeBoundArgs(const CXXConstructExpr *Construct,
                           SmallVectorImpl<const Expr *> &LifetimeBoundArgs) {
  const auto *Ctor = Construct->getConstructor();
  ArrayRef<const Expr *> Args(Construct->getArgs(), Construct->getNumArgs());
  findLifetimeBoundArgs(Ctor, Args, LifetimeBoundArgs);
  if (!LifetimeBoundArgs.empty() || !Ctor || !isStdView(Ctor->getParent()))
    return;
  appendPresumedBorrowSources(Ctor, Args, LifetimeBoundArgs);
}

/// Collects the arguments that \p Call declares [[clang::lifetimebound]],
/// including the implicit 'this' argument. Absent annotations, a call that
/// returns or operates on a std view, or to std::data or std::get, is treated
/// as if libc++ had annotated it.
void findLifetimeBoundArgs(const CallExpr *Call,
                           SmallVectorImpl<const Expr *> &LifetimeBoundArgs) {
  const FunctionDecl *Callee = Call->getDirectCallee();

  const Expr *ObjectArg = nullptr;
  unsigned ArgOffset = 0;
  if (isa<CXXOperatorCallExpr>(Call) && Callee &&
      Callee->isCXXInstanceMember() && Call->getNumArgs()) {
    ObjectArg = Call->getArg(0);
    ArgOffset = 1;
  } else if (auto *MemberCall = dyn_cast<CXXMemberCallExpr>(Call))
    ObjectArg = MemberCall->getImplicitObjectArgument();
  ArrayRef<const Expr *> Args(Call->getArgs() + ArgOffset,
                              Call->getNumArgs() - ArgOffset);

  if (auto *MD = dyn_cast_or_null<CXXMethodDecl>(Callee)) {
    if (ObjectArg && lifetimes::implicitObjectParamIsLifetimeBound(MD))
      LifetimeBoundArgs.push_back(ObjectArg);
  }
  findLifetimeBoundArgs(Callee, Args, LifetimeBoundArgs);
  if (!LifetimeBoundArgs.empty() || !Callee)
    return;

  bool IsStdAccessor =
      Callee->isInStdNamespace() &&
      (safeGetName(Callee) == "data" || safeGetName(Callee) == "get");
  if (!isStdViewType(Callee->getReturnType()) &&
      !(ObjectArg && isStdViewType(ObjectArg->getType())) && !IsStdAccessor)
    return;

  if (ObjectArg)
    LifetimeBoundArgs.push_back(ObjectArg);
  appendPresumedBorrowSources(Callee, Args, LifetimeBoundArgs);
}

/// Traces each of \p Args independently and requires every one to be safe.
bool tryToFindPtrOriginOfEach(
    ArrayRef<const Expr *> Args, bool StopAtFirstRefCountedObj,
    const std::function<bool(const clang::CXXRecordDecl *)> &isSafePtr,
    const std::function<bool(const clang::QualType)> &isSafePtrType,
    const std::function<bool(const clang::Decl *)> &isSafeGlobalDecl,
    const std::function<bool(const clang::Expr *, bool, bool, bool)> &callback,
    bool OriginDependsOnFullExpressionTemporary,
    bool PtrIsLifetimeBoundToOrigin) {
  for (const Expr *Arg : Args) {
    if (!tryToFindPtrOriginImpl(
            Arg, StopAtFirstRefCountedObj, /*FollowLifetimeBound=*/true,
            isSafePtr, isSafePtrType, isSafeGlobalDecl, callback,
            OriginDependsOnFullExpressionTemporary, PtrIsLifetimeBoundToOrigin))
      return false;
  }
  return true;
}

} // namespace

static bool tryToFindPtrOriginImpl(
    const Expr *E, bool StopAtFirstRefCountedObj, bool FollowLifetimeBound,
    std::function<bool(const clang::CXXRecordDecl *)> isSafePtr,
    std::function<bool(const clang::QualType)> isSafePtrType,
    std::function<bool(const clang::Decl *)> isSafeGlobalDecl,
    std::function<bool(const clang::Expr *, bool /*IsSafe*/,
                       bool /*OriginDependsOnFullExpressionTemporary*/,
                       bool /*PtrIsLifetimeBoundToOrigin*/)>
        callback,
    bool OriginDependsOnFullExpressionTemporary,
    bool PtrIsLifetimeBoundToOrigin) {
  while (E) {
    if (auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      if (auto *VD = dyn_cast_or_null<VarDecl>(DRE->getDecl())) {
        auto QT = VD->getType();
        auto IsImmortal = safeGetName(VD) == "NSApp";
        if (VD->hasGlobalStorage() && (IsImmortal || QT.isConstQualified()))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);
        if (VD->hasGlobalStorage() && isSafeGlobalDecl(VD))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);
        if (isImmortalVar(VD))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);

        if (FollowLifetimeBound && VD->isImplicit() && VD->isLocalVarDecl()) {
          if (auto *Init = VD->getInit()) {
            E = Init;
            continue;
          }
        }
      }
    }
    if (auto *Cleanups = dyn_cast<ExprWithCleanups>(E)) {
      E = Cleanups->getSubExpr();
      continue;
    }
    if (auto *tempExpr = dyn_cast<MaterializeTemporaryExpr>(E)) {
      if (tempExpr->getStorageDuration() == SD_FullExpression)
        OriginDependsOnFullExpressionTemporary = true;
      E = tempExpr->getSubExpr();
      continue;
    }
    if (auto *tempExpr = dyn_cast<CXXBindTemporaryExpr>(E)) {
      E = tempExpr->getSubExpr();
      continue;
    }
    if (auto *tempExpr = dyn_cast<CXXConstructExpr>(E)) {
      if (auto *C = tempExpr->getConstructor()) {
        if (auto *Class = C->getParent(); Class && isSafePtr(Class))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);

        if (FollowLifetimeBound) {
          SmallVector<const Expr *, 2> LifetimeBoundArgs;
          findLifetimeBoundArgs(tempExpr, LifetimeBoundArgs);
          if (!LifetimeBoundArgs.empty())
            return tryToFindPtrOriginOfEach(
                LifetimeBoundArgs, StopAtFirstRefCountedObj, isSafePtr,
                isSafePtrType, isSafeGlobalDecl, callback,
                /*OriginDependsOnFullExpressionTemporary=*/false,
                /*PtrIsLifetimeBoundToOrigin=*/true);
        }
        break;
      }
    }
    if (auto *TempExpr = dyn_cast<CXXUnresolvedConstructExpr>(E)) {
      if (isSafePtrType(TempExpr->getTypeAsWritten()))
        return callback(TempExpr, /*IsSafe=*/true,
                        OriginDependsOnFullExpressionTemporary,
                        PtrIsLifetimeBoundToOrigin);
    }
    if (auto *POE = dyn_cast<PseudoObjectExpr>(E)) {
      if (auto *RF = POE->getResultExpr()) {
        E = RF;
        continue;
      }
    }
    if (auto *tempExpr = dyn_cast<ParenExpr>(E)) {
      E = tempExpr->getSubExpr();
      continue;
    }
    if (auto *OpaqueValue = dyn_cast<OpaqueValueExpr>(E)) {
      E = OpaqueValue->getSourceExpr();
      continue;
    }
    if (auto *Expr = dyn_cast<ConditionalOperator>(E)) {
      return tryToFindPtrOriginImpl(Expr->getTrueExpr(),
                                    StopAtFirstRefCountedObj,
                                    FollowLifetimeBound, isSafePtr,
                                    isSafePtrType, isSafeGlobalDecl, callback,
                                    OriginDependsOnFullExpressionTemporary,
                                    PtrIsLifetimeBoundToOrigin) &&
             tryToFindPtrOriginImpl(Expr->getFalseExpr(),
                                    StopAtFirstRefCountedObj,
                                    FollowLifetimeBound, isSafePtr,
                                    isSafePtrType, isSafeGlobalDecl, callback,
                                    OriginDependsOnFullExpressionTemporary,
                                    PtrIsLifetimeBoundToOrigin);
    }
    if (auto *cast = dyn_cast<CastExpr>(E)) {
      if (StopAtFirstRefCountedObj) {
        if (auto *ConversionFunc =
                dyn_cast_or_null<FunctionDecl>(cast->getConversionFunction())) {
          if (isCtorOfSafePtr(ConversionFunc))
            return callback(E, /*IsSafe=*/true,
                            OriginDependsOnFullExpressionTemporary,
                            PtrIsLifetimeBoundToOrigin);
        }
        if (isa<CXXFunctionalCastExpr>(E) && isSafePtrType(cast->getType()))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);
      }
      // FIXME: This can give false "origin" that would lead to false negatives
      // in checkers. See https://reviews.llvm.org/D37023 for reference.
      E = cast->getSubExpr();
      continue;
    }
    if (auto *call = dyn_cast<CallExpr>(E)) {
      if (auto *Callee = call->getCalleeDecl()) {
        if (Callee->hasAttr<CFReturnsRetainedAttr>() ||
            Callee->hasAttr<NSReturnsRetainedAttr>() ||
            Callee->hasAttr<NSReturnsAutoreleasedAttr>()) {
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);
        }
      }

      if (call->isPRValue() && isSafePtrType(call->getType()))
        return callback(E, /*IsSafe=*/true,
                        OriginDependsOnFullExpressionTemporary,
                        PtrIsLifetimeBoundToOrigin);

      if (auto *memberCall = dyn_cast<CXXMemberCallExpr>(call)) {
        if (auto *decl = memberCall->getMethodDecl()) {
          std::optional<bool> IsGetterOfRefCt = isGetterOfSafePtr(decl);
          if (IsGetterOfRefCt && *IsGetterOfRefCt) {
            E = memberCall->getImplicitObjectArgument();
            if (StopAtFirstRefCountedObj) {
              return callback(E, /*IsSafe=*/true,
                              OriginDependsOnFullExpressionTemporary,
                              PtrIsLifetimeBoundToOrigin);
            }
            continue;
          }
          if (isGetterOfUniquePtr(decl)) {
            E = memberCall->getImplicitObjectArgument();
            continue;
          }
          if (isAccessorOfNeverDestroyed(decl)) {
            E = memberCall->getImplicitObjectArgument();
            continue;
          }
        }
      }

      if (auto *operatorCall = dyn_cast<CXXOperatorCallExpr>(E)) {
        if (auto *Callee = operatorCall->getDirectCallee()) {
          auto ClsName = safeGetName(Callee->getParent());
          if (isRefType(ClsName) || isCheckedPtr(ClsName) ||
              isRetainPtrOrOSPtr(ClsName) || ClsName == "unique_ptr" ||
              ClsName == "UniqueRef" || ClsName == "WeakPtr" ||
              ClsName == "WeakRef") {
            if (operatorCall->getNumArgs() == 1) {
              E = operatorCall->getArg(0);
              continue;
            }
          }
          auto *Method = dyn_cast<CXXMethodDecl>(Callee);
          if (Method && isAccessorOfNeverDestroyed(Method) &&
              operatorCall->getNumArgs() == 1) {
            E = operatorCall->getArg(0);
            continue;
          }
        }
      }

      if (auto *callee = call->getDirectCallee()) {
        if (isCtorOfSafePtr(callee)) {
          if (StopAtFirstRefCountedObj)
            return callback(E, /*IsSafe=*/true,
                            OriginDependsOnFullExpressionTemporary,
                            PtrIsLifetimeBoundToOrigin);

          E = call->getArg(0);
          continue;
        }

        if (isStdOrWTFMove(callee) && call->getNumArgs() == 1) {
          E = call->getArg(0)->IgnoreParenCasts();
          continue;
        }

        if (isSafePtrType(callee->getReturnType()))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);

        if (isSingleton(callee))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);

        if (callee->isInStdNamespace() && safeGetName(callee) == "forward") {
          E = call->getArg(0);
          continue;
        }

        if (isPtrConversion(callee)) {
          E = call->getArg(0);
          continue;
        }

        auto Name = safeGetName(callee);
        if (Name == "__builtin___CFStringMakeConstantString" ||
            Name == "NSStringFromSelector" || Name == "NSSelectorFromString" ||
            Name == "NSStringFromClass" || Name == "NSClassFromString" ||
            Name == "NSStringFromProtocol" || Name == "NSProtocolFromString")
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);
      } else if (auto *CalleeE = call->getCallee()) {
        if (auto *E = dyn_cast<DeclRefExpr>(CalleeE->IgnoreParenCasts())) {
          if (isSingleton(E->getFoundDecl()))
            return callback(E, /*IsSafe=*/true,
                            OriginDependsOnFullExpressionTemporary,
                            PtrIsLifetimeBoundToOrigin);
        }

        if (auto *MemberExpr = dyn_cast<CXXDependentScopeMemberExpr>(CalleeE)) {
          auto *Base = MemberExpr->getBase();
          auto MemberName = MemberExpr->getMember().getAsString();
          bool IsGetter = MemberName == "get" || MemberName == "ptr";
          if (Base && isSafePtrType(Base->getType()) && IsGetter)
            return callback(E, /*IsSafe=*/true,
                            OriginDependsOnFullExpressionTemporary,
                            PtrIsLifetimeBoundToOrigin);
        }
      }

      // Sometimes, canonical type erroneously turns Ref<T> into T.
      // Workaround this problem by checking again if the original type was
      // a SubstTemplateTypeParmType of a safe smart pointer type (e.g. Ref).
      if (auto *CalleeDecl = call->getCalleeDecl()) {
        if (auto *FD = dyn_cast<FunctionDecl>(CalleeDecl)) {
          auto RetType = FD->getReturnType();
          if (auto *Subst = dyn_cast<SubstTemplateTypeParmType>(RetType)) {
            if (auto *SubstType = Subst->desugar().getTypePtr()) {
              if (auto *RD = dyn_cast<RecordType>(SubstType)) {
                if (auto *CXX = dyn_cast<CXXRecordDecl>(RD->getDecl()))
                  if (isSafePtr(CXX))
                    return callback(E, /*IsSafe=*/true,
                                    OriginDependsOnFullExpressionTemporary,
                                    PtrIsLifetimeBoundToOrigin);
              }
            }
          }
        }
      }

      if (FollowLifetimeBound) {
        SmallVector<const Expr *, 2> LifetimeBoundArgs;
        findLifetimeBoundArgs(call, LifetimeBoundArgs);
        if (!LifetimeBoundArgs.empty())
          return tryToFindPtrOriginOfEach(
              LifetimeBoundArgs, StopAtFirstRefCountedObj, isSafePtr,
              isSafePtrType, isSafeGlobalDecl, callback,
              /*OriginDependsOnFullExpressionTemporary=*/false,
              /*PtrIsLifetimeBoundToOrigin=*/true);
      }
    }
    if (auto *ObjCMsgExpr = dyn_cast<ObjCMessageExpr>(E)) {
      if (auto *Method = ObjCMsgExpr->getMethodDecl()) {
        if (isSafePtrType(Method->getReturnType()))
          return callback(E, /*IsSafe=*/true,
                          OriginDependsOnFullExpressionTemporary,
                          PtrIsLifetimeBoundToOrigin);
      }
      auto Selector = ObjCMsgExpr->getSelector();
      auto NameForFirstSlot = Selector.getNameForSlot(0);
      if ((NameForFirstSlot == "class" || NameForFirstSlot == "superclass") &&
          !Selector.getNumArgs())
        return callback(E, /*IsSafe=*/true,
                        OriginDependsOnFullExpressionTemporary,
                        PtrIsLifetimeBoundToOrigin);
    }
    if (auto *ObjCProtocol = dyn_cast<ObjCProtocolExpr>(E))
      return callback(ObjCProtocol, /*IsSafe=*/true,
                      OriginDependsOnFullExpressionTemporary,
                      PtrIsLifetimeBoundToOrigin);
    if (auto *ObjCDict = dyn_cast<ObjCDictionaryLiteral>(E))
      return callback(ObjCDict, /*IsSafe=*/true,
                      OriginDependsOnFullExpressionTemporary,
                      PtrIsLifetimeBoundToOrigin);
    if (auto *ObjCArray = dyn_cast<ObjCArrayLiteral>(E))
      return callback(ObjCArray, /*IsSafe=*/true,
                      OriginDependsOnFullExpressionTemporary,
                      PtrIsLifetimeBoundToOrigin);
    if (auto *ObjCStr = dyn_cast<ObjCStringLiteral>(E))
      return callback(ObjCStr, /*IsSafe=*/true,
                      OriginDependsOnFullExpressionTemporary,
                      PtrIsLifetimeBoundToOrigin);
    if (auto *unaryOp = dyn_cast<UnaryOperator>(E)) {
      // FIXME: Currently accepts ANY unary operator. Is it OK?
      E = unaryOp->getSubExpr();
      continue;
    }
    if (auto *BoxedExpr = dyn_cast<ObjCBoxedExpr>(E)) {
      if (StopAtFirstRefCountedObj)
        return callback(BoxedExpr, /*IsSafe=*/true,
                        OriginDependsOnFullExpressionTemporary,
                        PtrIsLifetimeBoundToOrigin);
      E = BoxedExpr->getSubExpr();
      continue;
    }
    break;
  }
  // Some other expression.
  return callback(E, /*IsSafe=*/false, OriginDependsOnFullExpressionTemporary,
                  PtrIsLifetimeBoundToOrigin);
}

bool tryToFindPtrOrigin(
    const Expr *E, bool StopAtFirstRefCountedObj, bool FollowLifetimeBound,
    std::function<bool(const clang::CXXRecordDecl *)> isSafePtr,
    std::function<bool(const clang::QualType)> isSafePtrType,
    std::function<bool(const clang::Decl *)> isSafeGlobalDecl,
    std::function<bool(const clang::Expr *, bool /*IsSafe*/,
                       bool /*OriginDependsOnFullExpressionTemporary*/,
                       bool /*PtrIsLifetimeBoundToOrigin*/)>
        callback) {
  return tryToFindPtrOriginImpl(
      E, StopAtFirstRefCountedObj, FollowLifetimeBound, std::move(isSafePtr),
      std::move(isSafePtrType), std::move(isSafeGlobalDecl),
      std::move(callback),
      /*OriginDependsOnFullExpressionTemporary=*/false,
      /*PtrIsLifetimeBoundToOrigin=*/false);
}

bool originOutlivesCall(const Expr *E) {
  assert(E);
  auto IsCheckedLocalVarOrParam = [](const VarDecl *Decl) {
    auto Ty = Decl->getType();
    const CXXRecordDecl *CXXRD = Ty->getAsCXXRecordDecl();
    if (!CXXRD)
      CXXRD = Ty->getPointeeCXXRecordDecl();
    if (CXXRD && isWeakPtr(CXXRD))
      return false;
    return Decl->isLocalVarDeclOrParm();
  };
  if (auto *Ref = dyn_cast<DeclRefExpr>(E)) {
    auto *FoundDecl = Ref->getFoundDecl();
    if (auto *D = dyn_cast_or_null<VarDecl>(FoundDecl)) {
      if (IsCheckedLocalVarOrParam(D))
        return true;
      if (auto *ImplicitP = dyn_cast<ImplicitParamDecl>(D)) {
        auto Kind = ImplicitP->getParameterKind();
        if (Kind == ImplicitParamKind::ObjCSelf ||
            Kind == ImplicitParamKind::ObjCCmd ||
            Kind == ImplicitParamKind::CXXThis ||
            Kind == ImplicitParamKind::CXXVTT)
          return true;
      }
    } else if (auto *BD = dyn_cast_or_null<BindingDecl>(FoundDecl)) {
      if (VarDecl *VD = BD->getHoldingVar()) {
        if (IsCheckedLocalVarOrParam(VD))
          return true;
      }
    }
  }
  if (isa<CXXTemporaryObjectExpr>(E))
    return true; // A temporary lives until the end of this statement.
  if (isConstOwnerPtrMemberExpr(E))
    return true;

  // TODO: checker for method calls on non-refcounted objects
  return isa<CXXThisExpr>(E);
}

bool isNullPtr(const clang::Expr *E) {
  if (isa<CXXNullPtrLiteralExpr, GNUNullExpr>(E))
    return true;
  if (auto *Int = dyn_cast_or_null<IntegerLiteral>(E)) {
    if (Int->getValue().isZero())
      return true;
  }
  return false;
}

static const Expr *getConstOwnerPtrMember(const Expr *E) {
  if (auto *MCE = dyn_cast<CXXMemberCallExpr>(E)) {
    if (auto *Callee = MCE->getDirectCallee()) {
      auto Name = safeGetName(Callee);
      if (Name == "get" || Name == "ptr")
        E = MCE->getImplicitObjectArgument();
      if (isa<CXXConversionDecl>(Callee))
        E = MCE->getImplicitObjectArgument();
    }
  } else if (auto *OCE = dyn_cast<CXXOperatorCallExpr>(E)) {
    if (OCE->getOperator() == OO_Star && OCE->getNumArgs() == 1)
      E = OCE->getArg(0);
  }
  const ValueDecl *D = nullptr;
  if (auto *ME = dyn_cast<MemberExpr>(E))
    D = ME->getMemberDecl();
  else if (auto *IVR = dyn_cast<ObjCIvarRefExpr>(E))
    D = IVR->getDecl();
  if (!D)
    return nullptr;
  auto T = D->getType();
  return isOwnerPtrType(T) && T.isConstQualified() ? E : nullptr;
}

bool isConstOwnerPtrMemberExpr(const clang::Expr *E) {
  return getConstOwnerPtrMember(E);
}

static const FieldDecl *getFieldReturnedByGetter(const CXXMethodDecl *M) {
  const FunctionDecl *Def = nullptr;
  if (!M->getReturnType()->isReferenceType() || !M->hasBody(Def))
    return nullptr;
  auto *Body = dyn_cast_or_null<CompoundStmt>(Def->getBody());
  if (!Body || Body->size() != 1)
    return nullptr;
  auto *Ret = dyn_cast<ReturnStmt>(Body->body_front());
  if (!Ret || !Ret->getRetValue())
    return nullptr;
  auto *ME = dyn_cast<MemberExpr>(Ret->getRetValue()->IgnoreParenImpCasts());
  if (!ME || !isa<CXXThisExpr>(ME->getBase()->IgnoreParenImpCasts()))
    return nullptr;
  return dyn_cast<FieldDecl>(ME->getMemberDecl());
}

// Looks through casts, Borrow temporaries and accessors (get(), *, ->), and
// calls returning their argument (std::move, WTF::move, std::forward, borrow).
static const Expr *ignoreCastsMovesAndBorrows(const Expr *E) {
  while (true) {
    E = E->IgnoreParenCasts();
    if (auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E);
        BTE && isBorrowType(BTE->getType())) {
      E = BTE->getSubExpr();
      continue;
    }
    if (auto *CE = dyn_cast<CXXConstructExpr>(E);
        CE && CE->getNumArgs() == 1 && isBorrowType(CE->getType())) {
      E = CE->getArg(0);
      continue;
    }
    if (auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
      if (!VD || !VD->isLocalVarDecl() || !isBorrowType(VD->getType()) ||
          !VD->getInit())
        return E;
      E = VD->getInit();
      continue;
    }
    if (auto *MCE = dyn_cast<CXXMemberCallExpr>(E)) {
      if (!isBorrowReferentAccessor(MCE->getMethodDecl()))
        return E;
      E = MCE->getImplicitObjectArgument();
      continue;
    }
    if (auto *CE = dyn_cast<CallExpr>(E); CE && CE->getNumArgs() == 1) {
      auto *F = CE->getDirectCallee();
      if (F && (isStdOrWTFMove(F) || isStdForward(F) || isBorrowFunction(F))) {
        E = CE->getArg(0);
        continue;
      }
    }
    return E;
  }
}

// E has been stripped of MaterializeTemporaryExpr; CXXBindTemporaryExpr is a
// prvalue.
static bool isTemporaryObject(const Expr *E) {
  return !E->getType()->isPointerType() && E->isPRValue();
}

static bool callReturnsStaticStorage(const CallExpr *CE) {
  auto *F = CE->getDirectCallee();
  if (!F)
    return false;
  if (auto *M = dyn_cast<CXXMethodDecl>(F); M && !M->isStatic())
    return isAccessorOfNeverDestroyed(M);
  return isSingleton(F) ||
         (!CE->getNumArgs() && F->getReturnType()->isReferenceType());
}

static const Expr *getObjectArgument(const CallExpr *CE) {
  if (auto *MCE = dyn_cast<CXXMemberCallExpr>(CE))
    return MCE->getImplicitObjectArgument();
  if (isa<CXXOperatorCallExpr>(CE) && CE->getNumArgs())
    return CE->getArg(0);
  return nullptr;
}

static QualType getObjectType(const Expr *Object) {
  QualType T = ignoreCastsMovesAndBorrows(Object)->getType();
  return T->isPointerType() ? T->getPointeeType() : T;
}

// Whether Owner, possibly through a Borrow, is an owner type or an array, so
// that it owns its elements and its constness reaches them.
static bool ownsItsElements(const Expr *Owner) {
  QualType T = getObjectType(Owner);
  return T->isArrayType() || isOwnerClass(T->getAsCXXRecordDecl());
}

// Views, including a Borrow the checker cannot see through, own nothing.
static bool isViewType(QualType T) {
  return isStdView(T->getAsCXXRecordDecl()) || isBorrowType(T);
}

// Whether M, called on Object, returns storage that Object owns: Object is an
// owner, and M is operator->, or returns a reference and is operator[],
// operator*, lifetimebound, or an accessor of a standard owner.
static bool isOwnedStorageAccessor(const CXXMethodDecl *M, const Expr &Object) {
  if (!ownsItsElements(&Object) && !isViewType(getObjectType(&Object)))
    return false;
  auto Op = M->getOverloadedOperator();
  if (isArrowOperator(Op))
    return true;
  return M->getReturnType()->isReferenceType() &&
         (isElementAccessOperator(Op) ||
          lifetimes::implicitObjectParamIsLifetimeBound(M) ||
          lifetimes::shouldTrackImplicitObjectArg(
              Object, M, /*RunningUnderLifetimeSafety=*/true) ||
          isStdExpectedAccessor(M));
}

// The owner of the storage that E returns, for an owned-storage accessor that
// does not return a pointer (C[i], C.at(i), *W, W.value(), ...), or for W->.
static const Expr *getOwnerOfOwnedStorage(const Expr *E) {
  auto *CE = dyn_cast<CallExpr>(E);
  auto *M =
      CE ? dyn_cast_or_null<CXXMethodDecl>(CE->getDirectCallee()) : nullptr;
  auto *Owner = CE ? getObjectArgument(CE) : nullptr;
  if (!M || !Owner || !isOwnedStorageAccessor(M, *Owner))
    return nullptr;
  return isArrowOperator(M->getOverloadedOperator()) ||
                 !CE->getType()->isPointerType()
             ? Owner
             : nullptr;
}

static const Expr *getRangeOfForLoopVariable(const VarDecl *VD) {
  auto &Ctx = VD->getASTContext();
  for (auto &DS : Ctx.getParents(*VD)) {
    for (auto &P : Ctx.getParents(DS)) {
      if (auto *FS = P.get<CXXForRangeStmt>();
          FS && FS->getLoopVariable() == VD)
        return FS->getRangeInit();
    }
  }
  return nullptr;
}

static const Expr *getPointeeOfLocalPointer(const VarDecl *VD) {
  if (!VD->isLocalVarDecl() || !VD->getType()->isPointerType() ||
      !VD->getInit())
    return nullptr;
  auto *Init = VD->getInit()->IgnoreParenImpCasts();
  if (auto *CE = dyn_cast<CallExpr>(Init);
      CE && CE->getNumArgs() == 1 && isGetIf(CE->getDirectCallee()))
    Init = CE->getArg(0)->IgnoreParenImpCasts();
  auto *UO = dyn_cast<UnaryOperator>(Init);
  return UO && UO->getOpcode() == UO_AddrOf ? UO->getSubExpr() : nullptr;
}

static const ValueDecl *getLockDecl(const Expr *E) {
  E = E->IgnoreParenImpCasts();
  if (auto *UO = dyn_cast<UnaryOperator>(E))
    return getLockDecl(UO->getSubExpr());
  if (auto *ME = dyn_cast<MemberExpr>(E))
    return ME->getMemberDecl();
  if (auto *DRE = dyn_cast<DeclRefExpr>(E))
    return DRE->getDecl();
  return nullptr;
}

// RequiresCapabilityAttr is inherited by redeclarations, so the most recent
// declaration has all of them.
static bool requiresLock(const FunctionDecl *F, const ValueDecl *Lock) {
  if (!F)
    return false;
  for (auto *A :
       F->getMostRecentDecl()->specific_attrs<RequiresCapabilityAttr>()) {
    if (llvm::any_of(A->args(),
                     [&](const Expr *Arg) { return getLockDecl(Arg) == Lock; }))
      return true;
  }
  return false;
}

static bool isGuardOfLock(const VarDecl *VD, const ValueDecl *Lock) {
  auto *Record = VD->getType()->getAsCXXRecordDecl();
  if (!Record || !Record->hasAttr<ScopedLockableAttr>() || !VD->getInit())
    return false;
  auto *CE = dyn_cast<CXXConstructExpr>(VD->getInit()->IgnoreImplicit());
  return CE && llvm::any_of(CE->arguments(), [&](const Expr *Arg) {
           return getLockDecl(Arg) == Lock;
         });
}

// Whether Lock is held where Node is evaluated in F: held on entry (Held), or
// by a scoped guard declared earlier in an enclosing block. Fails inside a
// lambda or block, which may run after the lock is released. Nodes of a
// template body can be shared by its instantiations, so all parents are tried.
static bool isLockHeldAt(const DynTypedNode &Node, const FunctionDecl *F,
                         const ValueDecl *Lock, bool Held) {
  for (auto &Parent : F->getASTContext().getParents(Node)) {
    if (Parent.get<LambdaExpr>() || Parent.get<BlockExpr>())
      continue;
    if (auto *D = Parent.get<FunctionDecl>()) {
      if (D == F && Held)
        return true;
      continue;
    }
    bool HeldInParent = Held;
    if (auto *CS = Parent.get<CompoundStmt>()) {
      for (auto *S : CS->body()) {
        if (HeldInParent || S == Node.get<Stmt>())
          break;
        auto *DS = dyn_cast<DeclStmt>(S);
        HeldInParent = DS && llvm::any_of(DS->decls(), [&](const Decl *D) {
                         auto *VD = dyn_cast<VarDecl>(D);
                         return VD && isGuardOfLock(VD, Lock);
                       });
      }
    }
    if (isLockHeldAt(Parent, F, Lock, HeldInParent))
      return true;
  }
  return false;
}

namespace {
struct CallSite {
  const FunctionDecl *Caller;
  const FunctionDecl *Callee;
};
} // namespace

static bool isOwnerPtrStableDuringCall(const Expr *E, const CallSite &Call);
static bool objectOutlivesCall(const Expr *E, const CallSite &Call);

// A WTF_GUARDED_BY_LOCK member of this, while the caller holds the lock and
// the callee does not require it: -Wthread-safety checks that every write to
// the member holds the lock.
static bool isGuardedByHeldLock(const Expr *E, const CallSite &Call) {
  auto *ME = dyn_cast<MemberExpr>(ignoreCastsMovesAndBorrows(E));
  if (!ME || !isa<CXXThisExpr>(ME->getBase()->IgnoreParenImpCasts()) ||
      !Call.Caller)
    return false;
  for (auto *Guard : ME->getMemberDecl()->specific_attrs<GuardedByAttr>()) {
    for (auto *Arg : Guard->args()) {
      auto *Lock = getLockDecl(Arg);
      if (!Lock)
        continue;
      if (requiresLock(Call.Callee, Lock))
        return false;
      if (isLockHeldAt(DynTypedNode::create(*ME), Call.Caller, Lock,
                       requiresLock(Call.Caller, Lock)))
        return true;
    }
  }
  return false;
}

// Whether the frame owns the object E designates, so callees cannot reach it.
static bool isObjectInCallerFrame(const Expr *E) {
  E = ignoreCastsMovesAndBorrows(E);

  if (isViewType(E->getType())) {
    auto *Inner = E->IgnoreImplicit();
    if (auto *OCE = dyn_cast<CXXOperatorCallExpr>(Inner);
        OCE && isPipeOperator(OCE->getOperator()) && OCE->getNumArgs() == 2)
      return isObjectInCallerFrame(OCE->getArg(0));
    auto *MCE = dyn_cast<CXXMemberCallExpr>(Inner);
    return MCE &&
           lifetimes::implicitObjectParamIsLifetimeBound(
               MCE->getMethodDecl()) &&
           isObjectInCallerFrame(MCE->getImplicitObjectArgument());
  }

  if (auto *Owner = getOwnerOfOwnedStorage(E))
    return isObjectInCallerFrame(Owner);

  if (E->getType()->isPointerType())
    return false;
  if (isTemporaryObject(E))
    return true;

  if (auto *DRE = dyn_cast<DeclRefExpr>(E)) {
    if (isa<BindingDecl>(DRE->getDecl()))
      return true;
    auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    if (!VD)
      return false;
    if (VD->isCXXForRangeDecl() && VD->getType()->isReferenceType()) {
      auto *Range = getRangeOfForLoopVariable(VD);
      return Range && isObjectInCallerFrame(Range);
    }
    if (VD->isLocalVarDecl() && VD->getType()->isReferenceType())
      return VD->getInit() && isObjectInCallerFrame(VD->getInit());
    return VD->isLocalVarDeclOrParm() && !VD->getType()->isReferenceType();
  }

  if (auto *ME = dyn_cast<MemberExpr>(E)) {
    auto *FD = dyn_cast<FieldDecl>(ME->getMemberDecl());
    return FD && !FD->getType()->isReferenceType() &&
           isObjectInCallerFrame(ME->getBase());
  }
  return false;
}

// Whether E is a const object that nothing can mutate during the call: a const
// member, or a getter returning one, of a holder that outlives the call, a
// const global, or a local reference to one of these.
static bool isConstObjectOutlivingCall(const Expr *E, const CallSite &Call) {
  E = ignoreCastsMovesAndBorrows(E);
  if (auto *ME = dyn_cast<MemberExpr>(E)) {
    auto *FD = dyn_cast<FieldDecl>(ME->getMemberDecl());
    return FD && FD->getType().isConstQualified() &&
           objectOutlivesCall(ME->getBase(), Call);
  }
  if (auto *MCE = dyn_cast<CXXMemberCallExpr>(E)) {
    auto *FD = MCE->getMethodDecl()
                   ? getFieldReturnedByGetter(MCE->getMethodDecl())
                   : nullptr;
    return FD && FD->getType().isConstQualified() &&
           objectOutlivesCall(MCE->getImplicitObjectArgument(), Call);
  }
  auto *DRE = dyn_cast<DeclRefExpr>(E);
  auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
  if (!VD)
    return false;
  if (VD->hasGlobalStorage())
    return VD->getType().isConstQualified();
  return VD->isLocalVarDecl() && VD->getType()->isReferenceType() &&
         !VD->isCXXForRangeDecl() && VD->getInit() &&
         isConstObjectOutlivingCall(VD->getInit(), Call);
}

// Whether Storage, owned by Owner, keeps its value during the call: the frame
// owns Owner, or Owner owns its elements and a held lock guards it, or it is
// const and the constness reaches Storage (it does not through unique_ptr).
static bool isOwnedStorageStable(const Expr *Storage, const Expr *Owner,
                                 const CallSite &Call) {
  QualType T = Storage->getType();
  if (T->isPointerType())
    T = T->getPointeeType();
  return isObjectInCallerFrame(Owner) ||
         (ownsItsElements(Owner) &&
          (isGuardedByHeldLock(Owner, Call) ||
           (T.isConstQualified() && isConstObjectOutlivingCall(Owner, Call))));
}

// Whether Storage, owned by Owner, stays alive during the call: the frame owns
// Owner, or Owner owns its elements and a held lock guards it or it is const.
static bool isOwnedStorageAlive(const Expr *Owner, const CallSite &Call) {
  return isObjectInCallerFrame(Owner) ||
         (ownsItsElements(Owner) && (isGuardedByHeldLock(Owner, Call) ||
                                     isConstObjectOutlivingCall(Owner, Call)));
}

// Whether a variable holds an object that outlives the call.
static bool variableOutlivesCall(const VarDecl *VD, const CallSite &Call) {
  if (VD->hasGlobalStorage())
    return VD->getType().isConstQualified() || isImmortalVar(VD);

  if (isa<ParmVarDecl>(VD))
    return true;
  if (!VD->isLocalVarDecl())
    return false;

  if (!VD->getType()->isReferenceType())
    return true;

  if (VD->isCXXForRangeDecl()) {
    auto *Range = getRangeOfForLoopVariable(VD);
    return Range && isOwnedStorageAlive(Range, Call);
  }

  return VD->getInit() && objectOutlivesCall(VD->getInit(), Call);
}

// Whether the object E designates stays alive for the call, so its const
// members are stable slots.
static bool objectOutlivesCall(const Expr *E, const CallSite &Call) {
  E = ignoreCastsMovesAndBorrows(E);

  if (isObjectInCallerFrame(E) || isa<CXXThisExpr>(E))
    return true;

  if (auto *DRE = dyn_cast<DeclRefExpr>(E)) {
    auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    return VD && variableOutlivesCall(VD, Call);
  }

  if (auto *UO = dyn_cast<UnaryOperator>(E))
    return (UO->getOpcode() == UO_Deref || UO->getOpcode() == UO_AddrOf) &&
           objectOutlivesCall(UO->getSubExpr(), Call);

  if (auto *ME = dyn_cast<MemberExpr>(E)) {
    auto *FD = dyn_cast<FieldDecl>(ME->getMemberDecl());
    return FD && !FD->getType()->isReferenceType() &&
           !FD->getType()->isPointerType() &&
           objectOutlivesCall(ME->getBase(), Call);
  }

  if (auto *CE = dyn_cast<CallExpr>(E); CE && callReturnsStaticStorage(CE))
    return true;

  if (auto *OCE = dyn_cast<CXXOperatorCallExpr>(E);
      OCE && isDereferenceOperator(OCE->getOperator()) && OCE->getNumArgs() &&
      isRefOrCheckedPtrType(OCE->getArg(0)->getType()))
    return isOwnerPtrStableDuringCall(OCE->getArg(0), Call);

  auto *Owner = getOwnerOfOwnedStorage(E);
  return Owner && isOwnedStorageAlive(Owner, Call);
}

// Whether a variable is a stable slot, or refers to one.
static bool isVariableSlotStable(const VarDecl *VD, const Expr *Ref,
                                 const CallSite &Call) {
  bool IsLocalReference =
      VD->isLocalVarDecl() && VD->getType()->isReferenceType();

  if (IsLocalReference && VD->isCXXForRangeDecl()) {
    auto *Range = getRangeOfForLoopVariable(VD);
    return Range && isOwnedStorageStable(Ref, Range, Call);
  }

  if (IsLocalReference)
    return VD->getInit() && isOwnerPtrStableDuringCall(VD->getInit(), Call);

  if (VD->isLocalVarDeclOrParm())
    return true;

  return VD->hasGlobalStorage() &&
         (VD->getType().isConstQualified() || isImmortalVar(VD));
}

// Whether the smart-pointer slot E cannot be reassigned or destroyed during
// the call.
static bool isOwnerPtrStableDuringCall(const Expr *E, const CallSite &Call) {
  E = ignoreCastsMovesAndBorrows(E);

  if (auto *CO = dyn_cast<ConditionalOperator>(E))
    return isOwnerPtrStableDuringCall(CO->getTrueExpr(), Call) &&
           isOwnerPtrStableDuringCall(CO->getFalseExpr(), Call);
  if (auto *BCO = dyn_cast<BinaryConditionalOperator>(E))
    return isOwnerPtrStableDuringCall(BCO->getCommon(), Call) &&
           isOwnerPtrStableDuringCall(BCO->getFalseExpr(), Call);

  if (auto *UO = dyn_cast<UnaryOperator>(E)) {
    auto *DRE = dyn_cast<DeclRefExpr>(UO->getSubExpr()->IgnoreParenImpCasts());
    auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    auto *Object = VD ? getPointeeOfLocalPointer(VD) : nullptr;
    return UO->getOpcode() == UO_Deref && Object &&
           isOwnerPtrStableDuringCall(Object, Call);
  }

  if (isTemporaryObject(E))
    return true;

  if (auto *DRE = dyn_cast<DeclRefExpr>(E)) {
    if (isa<BindingDecl>(DRE->getDecl()))
      return true;
    auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    return VD && isVariableSlotStable(VD, E, Call);
  }

  if (auto *ME = dyn_cast<MemberExpr>(E)) {
    auto *FD = dyn_cast<FieldDecl>(ME->getMemberDecl());
    if (!FD)
      return false;
    if (FD->getType().isConstQualified())
      return objectOutlivesCall(ME->getBase(), Call);
    return isGuardedByHeldLock(ME, Call) ||
           isObjectInCallerFrame(ME->getBase());
  }

  auto *CE = dyn_cast<CallExpr>(E);
  if (!CE)
    return false;

  if (callReturnsStaticStorage(CE))
    return true;
  auto *M = dyn_cast_or_null<CXXMethodDecl>(CE->getDirectCallee());
  auto *Object = getObjectArgument(CE);
  if (!M || M->isStatic() || !Object)
    return false;

  if (auto *FD = getFieldReturnedByGetter(M))
    return FD->getType().isConstQualified() ? objectOutlivesCall(Object, Call)
                                            : isObjectInCallerFrame(Object);

  auto *Owner = getOwnerOfOwnedStorage(CE);
  return Owner && isOwnedStorageStable(CE, Owner, Call);
}

bool isOriginStableDuringCall(const Expr *Origin, const Decl *Caller,
                              const Decl *Callee) {
  CallSite Call{dyn_cast_or_null<FunctionDecl>(Caller),
                dyn_cast_or_null<FunctionDecl>(Callee)};
  if (auto *Member = getConstOwnerPtrMember(Origin)) {
    auto *ME = dyn_cast<MemberExpr>(Member);
    return isRetainPtrOrOSPtrType(Member->getType()) || !ME ||
           objectOutlivesCall(ME->getBase(), Call);
  }
  QualType T = Origin->getType();
  if (T->isPointerType())
    T = T->getPointeeType();
  return !isRefOrCheckedPtrType(T) || isOwnerPtrStableDuringCall(Origin, Call);
}

bool isExprToGetCheckedPtrCapableMember(const clang::Expr *E) {
  auto *ME = dyn_cast<MemberExpr>(E);
  if (!ME)
    return false;
  auto *Base = ME->getBase();
  if (!Base)
    return false;
  if (!isa<CXXThisExpr>(Base->IgnoreParenCasts()))
    return false;
  auto *D = ME->getMemberDecl();
  if (!D)
    return false;
  auto T = D->getType();
  auto *CXXRD = T->getAsCXXRecordDecl();
  if (!CXXRD)
    return false;
  auto result = isCheckedPtrCapable(CXXRD);
  return result && *result;
}

bool isAllocInit(const Expr *E, const Expr **InnerExpr) {
  auto *ObjCMsgExpr = dyn_cast<ObjCMessageExpr>(E);
  if (auto *POE = dyn_cast<PseudoObjectExpr>(E)) {
    if (unsigned ExprCount = POE->getNumSemanticExprs()) {
      auto *Expr = POE->getSemanticExpr(ExprCount - 1)->IgnoreParenCasts();
      ObjCMsgExpr = dyn_cast<ObjCMessageExpr>(Expr);
      if (InnerExpr)
        *InnerExpr = ObjCMsgExpr;
    }
  }
  if (!ObjCMsgExpr)
    return false;
  auto Selector = ObjCMsgExpr->getSelector();
  auto NameForFirstSlot = Selector.getNameForSlot(0);
  if (NameForFirstSlot.starts_with("alloc") ||
      NameForFirstSlot.starts_with("copy") ||
      NameForFirstSlot.starts_with("mutableCopy")) {
    if (auto *MD = ObjCMsgExpr->getMethodDecl()) {
      if (MD->getReturnType()->isVoidType())
        return false;
    }
    return true;
  }
  if (!NameForFirstSlot.starts_with("init") &&
      !NameForFirstSlot.starts_with("_init"))
    return false;
  if (!ObjCMsgExpr->isInstanceMessage())
    return false;
  auto *Receiver = ObjCMsgExpr->getInstanceReceiver();
  if (!Receiver)
    return false;
  Receiver = Receiver->IgnoreParenCasts();
  if (auto *Inner = dyn_cast<ObjCMessageExpr>(Receiver)) {
    if (InnerExpr)
      *InnerExpr = Inner;
    auto InnerSelector = Inner->getSelector();
    return InnerSelector.getNameForSlot(0).starts_with("alloc");
  } else if (auto *CE = dyn_cast<CallExpr>(Receiver)) {
    if (InnerExpr)
      *InnerExpr = CE;
    if (auto *Callee = CE->getDirectCallee()) {
      if (Callee->getDeclName().isIdentifier()) {
        auto CalleeName = Callee->getName();
        return CalleeName.starts_with("alloc");
      }
    }
  }
  return false;
}

ObjCInterfaceDecl *getObjCDeclFromObjCPtr(const Type *TypePtr) {
  auto *PointeeType = TypePtr->getPointeeType().getTypePtrOrNull();
  if (!PointeeType)
    return nullptr;
  auto *Desugared = PointeeType->getUnqualifiedDesugaredType();
  if (!Desugared)
    return nullptr;
  if (auto *ObjCType = dyn_cast<ObjCInterfaceType>(Desugared))
    return ObjCType->getDecl();
  if (auto *ObjCType = dyn_cast<ObjCObjectType>(Desugared))
    return ObjCType->getInterface();
  return nullptr;
}

class EnsureFunctionVisitor
    : public ConstStmtVisitor<EnsureFunctionVisitor, bool> {
public:
  bool VisitStmt(const Stmt *S) {
    for (const Stmt *Child : S->children()) {
      if (Child && !Visit(Child))
        return false;
    }
    return true;
  }

  bool VisitReturnStmt(const ReturnStmt *RS) {
    if (auto *RV = RS->getRetValue()) {
      RV = RV->IgnoreParenCasts();
      if (isNullPtr(RV))
        return true;
      return isConstOwnerPtrMemberExpr(RV);
    }
    return false;
  }
};

bool EnsureFunctionAnalysis::isACallToEnsureFn(const clang::Expr *E) const {
  auto *MCE = dyn_cast<CXXMemberCallExpr>(E);
  if (!MCE)
    return false;
  auto *Callee = MCE->getDirectCallee();
  if (!Callee)
    return false;
  auto *Body = Callee->getBody();
  if (!Body || Callee->isVirtualAsWritten())
    return false;
  auto [CacheIt, IsNew] = Cache.insert(std::make_pair(Callee, false));
  if (IsNew)
    CacheIt->second = EnsureFunctionVisitor().Visit(Body);
  return CacheIt->second;
}

} // namespace clang
