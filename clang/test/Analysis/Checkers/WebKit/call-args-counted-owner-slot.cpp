// RUN: %clang_analyze_cc1 -analyzer-checker=alpha.webkit.UncountedCallArgsChecker -verify %s

#include "mock-types.h"

// A raw pointer borrowed from a smart pointer is only kept alive while that smart pointer is not reassigned, cleared,
// moved from or destroyed. The checker accepts the borrow only when the smart pointer's storage is stable for the call.

void consume(RefCountable*);
void consumeRef(RefCountable&);

namespace std {
template <typename T> struct optional {
  T* operator->();
  const T* operator->() const;
  T& operator*();
  const T& operator*() const;
  T& value();
  const T& value() const;
  T m_storage;
};
}

// Owners are identified by [[gsl::Owner]], and their named accessors by [[clang::lifetimebound]], as WTF::Vector would be.
template <typename T> struct [[gsl::Owner]] List {
  T& operator[](unsigned);
  const T& operator[](unsigned) const;
  T& at(unsigned) [[clang::lifetimebound]];
  const T& at(unsigned) const [[clang::lifetimebound]];
  T* begin();
  T* end();
  const T* begin() const;
  const T* end() const;
};

namespace owner_slot {

const RefPtr<RefCountable>& sharedObj();

struct Aggregate {
  RefPtr<RefCountable> member;
};

template <typename T> struct Box {
  T& value() { return m_value; }
  T m_value;
};

class Holder {
public:
  const RefPtr<RefCountable>& obj() const { return m_obj; }
  const RefPtr<RefCountable>& constObj() const { return m_constObj; }
  const RefPtr<Holder>& next() const { return m_next; }
  const RefPtr<RefCountable>& opaqueObj() const;

  void ref() const;
  void deref() const;

  void members();
  void stableForms(RefPtr<RefCountable> byValue, const RefPtr<RefCountable>& byRef);

  RefPtr<RefCountable> m_obj;
  const RefPtr<RefCountable> m_constObj;
  RefPtr<Holder> m_next;
  const Ref<Holder> m_constNext;
  const std::unique_ptr<Holder> m_ownedHolder;
  List<RefPtr<RefCountable>> m_list;
  std::optional<RefPtr<RefCountable>> m_optional;
};

void Holder::members() {
  consume(m_obj.get());
  // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(m_obj);
  // expected-warning@-1{{Function argument 'this->m_obj' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(obj().get());
  // expected-warning@-1{{Function argument 'this->obj().get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(opaqueObj().get());
  // expected-warning@-1{{Function argument 'this->opaqueObj().get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(next()->obj().get());
  // expected-warning@-1{{Function argument 'this->next()->obj().get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(m_next->m_obj.get());
  // expected-warning@-1{{Function argument 'this->m_next->m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}

  // Const members, directly or through a simple getter, of a stable object.
  consume(m_constObj.get());
  consume(constObj().get());
  consume(m_constNext->m_constObj.get());
  // A const member of an object reached through a reassignable slot is not stable: reassigning m_next can destroy the Holder
  // that owns m_constObj.
  consume(m_next->m_constObj.get());
  // expected-warning@-1{{Function argument 'this->m_next->m_constObj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  // ...but through an owning wrapper whose own storage is stable, it is.
  consume(m_ownedHolder->m_constObj.get());

  // Containers and wrappers that are members are not stable.
  consume(m_list[0].get());
  // expected-warning@-1{{Function argument 'this->m_list[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  for (auto& item : m_list)
    consume(item.get());
  // expected-warning@-1{{Function argument 'item.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(m_optional->get());
  // expected-warning@-1{{Function argument 'this->m_optional->get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}

  auto& alias = m_obj;
  consume(alias.get());
  // expected-warning@-1{{Function argument 'alias.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}

  // Temporaries live until the end of the full expression.
  consume(RefPtr<RefCountable> { m_obj }.get());
}

void Holder::stableForms(RefPtr<RefCountable> byValue, const RefPtr<RefCountable>& byRef) {
  RefPtr<RefCountable> local = m_obj;
  consume(local.get());
  consume(local);
  consume(byValue.get());
  consume(byRef.get()); // reference parameters remain the caller's responsibility

  Aggregate aggregate;
  consume(aggregate.member.get());
  Box<RefPtr<RefCountable>> box;
  consume(box.value().get());

  // Argument-less accessors returning a reference can only refer to static storage.
  consume(sharedObj().get());
  // Casts denote the same (stable) parameter slot.
  consume(const_cast<RefPtr<RefCountable>&>(byRef).get());
  // Structured bindings of a local.
  auto& [bound] = aggregate;
  consume(bound.get());

  // Owning wrappers and containers that are by-value locals or temporaries.
  std::optional<RefPtr<RefCountable>> optionalLocal;
  consume(optionalLocal->get());
  consume((*optionalLocal).get());
  consume(optionalLocal.value().get());
  std::optional<Aggregate> optionalAggregate;
  consume(optionalAggregate->member.get());
  List<RefPtr<RefCountable>> list;
  consume(list[0].get());
  consume(list.at(0).get());
  for (auto& item : list)
    consume(item.get());
  std::unique_ptr<List<RefPtr<RefCountable>>> ownedList;
  consume(ownedList->at(0).get());

  Holder& other = *this;
  consume(other.m_obj.get());
  // expected-warning@-1{{Function argument 'other.m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

} // namespace owner_slot

namespace lock_guarded {

struct __attribute__((capability("lock"))) Lock {
  void lock() __attribute__((acquire_capability()));
  void unlock() __attribute__((release_capability()));
};

struct __attribute__((scoped_lockable)) Locker {
  explicit Locker(Lock& lock) __attribute__((acquire_capability(lock)));
  ~Locker() __attribute__((release_capability()));
};

class Guarded {
public:
  void withLocker();
  void requiresLock() __attribute__((requires_capability(m_lock)));
  void withoutLock();
  void lockScopeEnded();
  void calleeRequiresLock();
  void unannotated();
  void lambdaUnderLocker();
  template <typename Visitor> void visit(Visitor&);
  void lambdaInRequiresLock() __attribute__((requires_capability(m_lock)));

  void takeRequiringLock(RefCountable*) __attribute__((requires_capability(m_lock)));

  Lock m_lock;
  RefPtr<RefCountable> m_obj __attribute__((guarded_by(m_lock)));
  List<RefPtr<RefCountable>> m_list __attribute__((guarded_by(m_lock)));
  RefPtr<RefCountable> m_unguarded;
};

void Guarded::withLocker() {
  Locker locker { m_lock };
  consume(m_obj.get());
  consume(m_list[0].get());
  for (auto& item : m_list)
    consume(item.get());
}

void Guarded::requiresLock() {
  consume(m_obj.get());
}

void Guarded::withoutLock() {
  consume(m_obj.get());
  // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

void Guarded::lockScopeEnded() {
  {
    Locker locker { m_lock };
  }
  consume(m_obj.get());
  // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

void Guarded::calleeRequiresLock() {
  Locker locker { m_lock };
  takeRequiringLock(m_obj.get()); // the callee may write m_obj
  // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'lock_guarded::Guarded::takeRequiringLock') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

void Guarded::unannotated() {
  Locker locker { m_lock };
  consume(m_unguarded.get());
  // expected-warning@-1{{Function argument 'this->m_unguarded.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// Non-dependent nodes of a template body can be shared by its instantiations.
template <typename Visitor> void Guarded::visit(Visitor&) {
  Locker locker { m_lock };
  for (auto& item : m_list)
    consume(item.get());
}
struct VisitorA { };
struct VisitorB { };
template void Guarded::visit(VisitorA&);
template void Guarded::visit(VisitorB&);

template <typename F> void runLater(F&&) { }

// A lambda may run after the lock is released.
void Guarded::lambdaUnderLocker() {
  Locker locker { m_lock };
  runLater([this] {
    consume(m_obj.get());
    // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  });
}

void Guarded::lambdaInRequiresLock() {
  runLater([this] {
    consume(m_obj.get());
    // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  });
}

} // namespace lock_guarded

namespace more_forms {

template <typename T> struct Borrow {
  Borrow(T& object [[clang::lifetimebound]]);
  ~Borrow(); // non-trivial, like WTF::Borrow: the call result is wrapped in a CXXBindTemporaryExpr
  T& get() const;
  decltype(auto) operator[](unsigned index) const { return get()[index]; }
};
template <typename T> Borrow<T> borrow(T& object [[clang::lifetimebound]]);

template <typename T> struct [[gsl::Owner]] expected {
  T* operator->();
  T& operator*();
};

template <typename T> struct Variant {
  T m_storage;
};
template <typename T, typename V> T* get_if(V*);
template <typename T, typename V> const T* get_if(const V*);

struct Frame {
  RefPtr<RefCountable> obj;
};

class Holder {
public:
  void ref() const;
  void deref() const;

  void borrowed();
  void viaExpected();
  void conditional(const RefPtr<RefCountable>& a, const RefPtr<RefCountable>& b);
  void viaGetIf() const;

  List<RefPtr<RefCountable>> m_list;
  RefPtr<RefCountable> m_obj;
  const Variant<Ref<RefCountable>> m_constVariant;
  Variant<Ref<RefCountable>> m_variant;
};

void Holder::borrowed() {
  List<RefPtr<RefCountable>> local;
  for (auto& item : borrow(local).get())
    consume(item.get());
  for (auto& item : borrow(m_list).get())
    consume(item.get());
  // expected-warning@-1{{Function argument 'item.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

void Holder::viaExpected() {
  expected<Frame> frame;
  consume(frame->obj.get());
  expected<RefPtr<RefCountable>> result;
  consume(result->get());
}

void Holder::conditional(const RefPtr<RefCountable>& a, const RefPtr<RefCountable>& b) {
  consume((a ? a : b).get());
  consume((a ? a : m_obj).get());
  // expected-warning@-1{{Function argument '(a ? a : this->m_obj).get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

void Holder::viaGetIf() const {
  if (auto* value = get_if<Ref<RefCountable>>(&m_constVariant))
    consumeRef(*value);
  if (auto* value = get_if<Ref<RefCountable>>(&m_variant))
    consumeRef(*value);
  // expected-warning@-1{{Function argument '*value' (to 'consumeRef') is a raw reference to RefPtr-capable type 'RefCountable'}}
}

} // namespace more_forms

// std::forward is looked through like std::move; a function of the same name outside std is not.
namespace std {
template <typename T> T&& forward(typename remove_reference<T>::type& t) { return static_cast<T&&>(t); }
} // namespace std

namespace notstd {
template <typename T> T& forward(T& t) { return t; }
} // namespace notstd

namespace forwarding {

void forwardLocal() {
  RefPtr<RefCountable> local;
  consume(std::forward<RefPtr<RefCountable>&>(local).get());
  consume(notstd::forward(local).get());
  // expected-warning@-1{{Function argument 'notstd::forward(local).get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

} // namespace forwarding

namespace holding_object {

// The object holding a const member must itself be kept alive. `this`, parameters and locals count, whatever their type, as
// elsewhere in the WebKit checkers.
struct Plain {
  const RefPtr<RefCountable> m_c;
  void method();
};

struct Counted {
  void ref() const;
  void deref() const;
  const RefPtr<RefCountable> m_c;
  RefPtr<Counted> m_next;
  void localReference();
};

void Plain::method() {
  consume(m_c.get());
}

void plainReference(const Plain& p) {
  consume(p.m_c.get());
}

void plainByValue(Plain p) {
  consume(p.m_c.get());
}

void countedReference(const Counted& c) {
  consume(c.m_c.get());
}

void Counted::localReference() {
  consume(m_c.get());
  auto& next = *m_next;
  consume(next.m_c.get());
  // expected-warning@-1{{Function argument 'next.m_c.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// Static storage, by the same heuristic as for slots: singletons and argument-less functions returning a reference.
struct Service {
  static Service& singleton();
  const RefPtr<RefCountable> m_c;
};

Plain& sharedPlain();
Plain& plainFor(int);

void staticStorageHolders() {
  consume(Service::singleton().m_c.get());
  auto& service = Service::singleton();
  consume(service.m_c.get());
  consume(sharedPlain().m_c.get());
  consume(plainFor(1).m_c.get());
  // expected-warning@-1{{Function argument 'plainFor(1).m_c.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// The payload of an owning wrapper reached through value() is as stable as the wrapper.
std::optional<Plain> makePlain();

struct HasOptional {
  std::optional<Plain> m_optional;
  void method();
};

void optionalValueHolder() {
  auto possible = makePlain();
  auto& plain = possible.value();
  consume(plain.m_c.get());
  consume(possible.value().m_c.get());
}

void HasOptional::method() {
  consume(m_optional.value().m_c.get());
  // expected-warning@-1{{Function argument 'this->m_optional.value().m_c.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// `this` is trusted in constructors, destructors and lambdas too, so its const members are stable there; its other members
// are not.
int useAndReturn(RefCountable*);
template <typename F> void runLater(F&&) { }

struct Constructed {
  Constructed();
  ~Constructed();
  void method();
  const RefPtr<RefCountable> m_c;
  RefPtr<RefCountable> m_mutable;
  int m_derived;
};

Constructed::Constructed()
  : m_derived(useAndReturn(m_c.get())) {
  consume(m_c.get());
  consume(m_mutable.get());
  // expected-warning@-1{{Function argument 'this->m_mutable.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  runLater([this] {
    consume(m_c.get());
    consume(m_mutable.get());
    // expected-warning@-1{{Function argument 'this->m_mutable.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  });
}

Constructed::~Constructed() {
  consume(m_c.get());
}

void Constructed::method() {
  consume(m_c.get());
}

} // namespace holding_object

namespace regression_forms {

struct Aggregate {
  RefPtr<RefCountable> member;
};

struct Plain {
  const RefPtr<RefCountable> m_c;
};

struct CheckedHolder {
  void incrementCheckedPtrCount() const;
  void decrementCheckedPtrCount() const;
  const RefPtr<RefCountable> m_c;
};

Aggregate* someAggregate(int);

// A member reached through `->` is owned by the frame only if the pointer is an owning wrapper the frame owns.
void arrowMembers() {
  std::unique_ptr<Aggregate> owned;
  consume(owned->member.get());
  std::optional<Aggregate> optional;
  consume(optional->member.get());
  Aggregate local;
  Aggregate* toLocal = &local;
  consume(toLocal->member.get());
  // expected-warning@-1{{Function argument 'toLocal->member.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  Aggregate* raw = someAggregate(0);
  consume(raw->member.get());
  // expected-warning@-1{{Function argument 'raw->member.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// Elements of containers owned by the frame, also through an owning wrapper.
void ownedElements() {
  std::optional<List<RefPtr<RefCountable>>> optionalList;
  consume(optionalList->at(0).get());
  consume(optionalList.value()[0].get());
  std::unique_ptr<List<RefPtr<RefCountable>>> ownedList;
  consume((*ownedList)[0].get());
}

// Holders of const members: parameters and local pointers count, whatever their type.
void checkedReference(const CheckedHolder& h) {
  consume(h.m_c.get());
}

void plainPointer(const Plain* p) {
  consume(p->m_c.get());
}

const Plain* somePlain();

void plainLocalPointer() {
  const Plain* p = somePlain();
  consume(p->m_c.get());
}

// Globals: const ones are stable, mutable ones are not.
const RefPtr<RefCountable> constGlobal;
RefPtr<RefCountable> mutableGlobal;
const Plain constPlainGlobal { };
Plain plainGlobal;

void globals() {
  consume(constGlobal.get());
  consume(mutableGlobal.get());
  // expected-warning@-1{{Function argument 'mutableGlobal.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(constPlainGlobal.m_c.get());
  consume(plainGlobal.m_c.get());
  // expected-warning@-1{{Function argument 'plainGlobal.m_c.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// Range-for variables are judged by their container.
struct HasPlains {
  List<Plain> m_plains;
  void method();
};

void HasPlains::method() {
  List<Plain> plains;
  for (auto& p : plains)
    consume(p.m_c.get());
  // Elements of a local container are owned by the frame, however they are reached.
  consume(plains[0].m_c.get());
  auto& first = plains[0];
  consume(first.m_c.get());
  for (auto& p : m_plains)
    consume(p.m_c.get());
    // expected-warning@-1{{Function argument 'p.m_c.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// A view, unlike a container, does not own its elements, even as a local or temporary.
template <typename T> struct [[gsl::Pointer]] View {
  T& operator[](unsigned) const;
};

struct HasList {
  void ref() const;
  void deref() const;
  List<RefPtr<RefCountable>> m_list;
  View<RefPtr<RefCountable>> view();
  void method();
  void lifetimeBoundViews();
};

// A view returned by a lifetimebound method is judged by its object, like HashMap::values().
template <typename T> struct ViewableList {
  View<T> view() [[clang::lifetimebound]];
};

void HasList::lifetimeBoundViews() {
  ViewableList<RefPtr<RefCountable>> local;
  consume(local.view()[0].get());
  auto localView = local.view();
  consume(localView[0].get());
  // expected-warning@-1{{Function argument 'localView[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

struct HasViewableList {
  void ref() const;
  void deref() const;
  ViewableList<RefPtr<RefCountable>> m_list;
  void method() {
    consume(m_list.view()[0].get());
    // expected-warning@-1{{Function argument 'this->m_list.view()[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  }
};

void HasList::method() {
  auto local = view();
  consume(local[0].get());
  // expected-warning@-1{{Function argument 'local[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  consume(view()[0].get());
  // expected-warning@-1{{Function argument 'this->view()[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

} // namespace regression_forms

namespace regression_locks {

using lock_guarded::Lock;
using lock_guarded::Locker;

struct Guarded {
  void ref() const;
  void deref() const;
  void parenthesizedLocker();
  Lock m_lock;
  RefPtr<RefCountable> m_obj __attribute__((guarded_by(m_lock)));
};

void Guarded::parenthesizedLocker() {
  Locker locker(m_lock);
  consume(m_obj.get());
}

// requires_capability on a later declaration only, of the caller and of the callee.
struct LaterAnnotated {
  void ref() const;
  void deref() const;
  void callerAnnotatedLater();
  void calleeAnnotatedLater();
  void take(RefCountable*);
  Lock m_lock;
  RefPtr<RefCountable> m_obj __attribute__((guarded_by(m_lock)));
};

void LaterAnnotated::callerAnnotatedLater() __attribute__((requires_capability(m_lock))) {
  consume(m_obj.get());
}

void takeRequiring(LaterAnnotated&, RefCountable*);
void takeRequiring(LaterAnnotated& holder, RefCountable*) __attribute__((requires_capability(holder.m_lock)));

void LaterAnnotated::calleeAnnotatedLater() {
  Locker locker { m_lock };
  takeRequiring(*this, m_obj.get());
  // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'regression_locks::takeRequiring') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

} // namespace regression_locks

namespace const_owners {

struct Plain {
  const RefPtr<RefCountable> m_c;
};

template <typename T> struct [[gsl::Pointer]] View {
  T& operator[](unsigned) const;
};

struct Holder {
  void ref() const;
  void deref() const;
  void method();
  const List<RefPtr<RefCountable>> m_constList;
  const List<Plain> m_constPlains;
  const std::optional<RefPtr<RefCountable>> m_constOptional;
  const std::unique_ptr<Plain> m_ownedPlain;
  const View<RefPtr<RefCountable>> m_constView;
  List<RefPtr<RefCountable>> m_list;
};

void Holder::method() {
  // Storage owned by a const owner stays put when the constness reaches it: elements of a const container, the payload of a
  // const optional.
  consume(m_constList[0].get());
  consume(m_constList.at(0).get());
  for (auto& item : m_constList)
    consume(item.get());
  consume(m_constPlains[0].m_c.get());
  consume(m_constOptional->get());
  consume((*m_constOptional).get());
  consume(m_constOptional.value().get());
  // A const unique_ptr keeps its pointee alive, so the pointee's const members are stable.
  consume(m_ownedPlain->m_c.get());
  // A const view keeps nothing alive or unchanged.
  consume(m_constView[0].get());
  // expected-warning@-1{{Function argument 'this->m_constView[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  // The elements of a mutable container can change.
  consume(m_list[0].get());
  // expected-warning@-1{{Function argument 'this->m_list[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// The payload of a wrapper passed by reference is no more stable than any other object passed by reference.
void optionalReference(const std::optional<Plain>& p) {
  consume(p.value().m_c.get());
  // expected-warning@-1{{Function argument 'p.value().m_c.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// A range adaptor views its range: r | adaptor is as owned as r.
struct ReverseAdaptor { };
template <typename R> View<RefPtr<RefCountable>> operator|(R&, ReverseAdaptor);

struct Adapted {
  void ref() const;
  void deref() const;
  List<RefPtr<RefCountable>> m_list;
  void method() {
    List<RefPtr<RefCountable>> local;
    consume((local | ReverseAdaptor { })[0].get());
    consume((m_list | ReverseAdaptor { })[0].get());
    // expected-warning@-1{{Function argument '(this->m_list | ReverseAdaptor{})[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  }
};

} // namespace const_owners

namespace attribute_identification {

// The primary template owns its value, the reference specialization does not, like WebCore::ExceptionOr.
template <typename T> struct [[gsl::Owner]] Result {
  T& value() [[clang::lifetimebound]];
};
template <typename T> struct Result<T&> {
  T& value() [[clang::lifetimebound]];
};

// Without [[gsl::Owner]], a container's elements are not owned storage.
template <typename T> struct Unannotated {
  T& operator[](unsigned);
};

struct Node {
  void ref() const;
  void deref() const;
  RefPtr<RefCountable> m_obj;
};

void ownersOnly() {
  Result<RefPtr<RefCountable>> owning;
  consume(owning.value().get());
  Result<RefPtr<RefCountable>&> referring;
  consume(referring.value().get());
  // expected-warning@-1{{Function argument 'referring.value().get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  Unannotated<RefPtr<RefCountable>> unannotated;
  consume(unannotated[0].get());
  // expected-warning@-1{{Function argument 'unannotated[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  // A RefPtr shares its pointee, so the pointee's members are not owned by the frame.
  RefPtr<Node> node;
  consume((*node).m_obj.get());
  // expected-warning@-1{{Function argument '(* node).m_obj.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

} // namespace attribute_identification

namespace attributes_not_names {

// Owners and their accessors are identified by attributes, not by their names.

struct Aggregate {
  RefPtr<RefCountable> member;
};

// An owner whose name is not that of a known owning wrapper.
template <typename T> struct [[gsl::Owner]] Owned {
  T* operator->();
  T& operator*();
};

// An accessor whose name is not that of a known accessor (at, front, back, value, ...).
template <typename T> struct [[gsl::Owner]] Stack {
  T& top() [[clang::lifetimebound]];
};

// Accessor names typical of owners, on classes that do not own what they return, like WTF::ReferenceWrapperVector and
// WTF::CagedPtr.
template <typename T> struct ReferenceList {
  T& at(unsigned) [[clang::lifetimebound]];
};
template <typename T> struct Caged {
  T& at(unsigned) const;
};

// Borrowing functions are recognized by returning a Borrow of their lifetimebound argument, not by their name.
template <typename T> more_forms::Borrow<T> lend(T& object [[clang::lifetimebound]]);
template <typename T> more_forms::Borrow<T> unknownBorrow(T& object);

struct Holder {
  void ref() const;
  void deref() const;
  void method();
  void borrowedLocals();
  List<RefPtr<RefCountable>> m_list;
};

void Holder::method() {
  Owned<Aggregate> owned;
  consume(owned->member.get());
  consume((*owned).member.get());
  Stack<RefPtr<RefCountable>> stack;
  consume(stack.top().get());

  ReferenceList<RefPtr<RefCountable>> references;
  consume(references.at(0).get());
  // expected-warning@-1{{Function argument 'references.at(0).get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
  Caged<RefPtr<RefCountable>> caged;
  consume(caged.at(0).get());
  // expected-warning@-1{{Function argument 'caged.at(0).get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}

  List<RefPtr<RefCountable>> local;
  for (auto& item : lend(local).get())
    consume(item.get());
  // A Borrow the checker cannot see through is a view: it does not make what it refers to owned by the frame.
  for (auto& item : unknownBorrow(m_list).get())
    consume(item.get());
    // expected-warning@-1{{Function argument 'item.get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

// A Borrow local, which cannot be reassigned, is judged by what it borrows.
void Holder::borrowedLocals() {
  List<RefPtr<RefCountable>> local;
  more_forms::Borrow<List<RefPtr<RefCountable>>> borrowedLocal = local;
  consume(borrowedLocal[0].get());
  more_forms::Borrow<List<RefPtr<RefCountable>>> borrowedMember { m_list };
  consume(borrowedMember[0].get());
  // expected-warning@-1{{Function argument 'borrowedMember[0].get()' (to 'consume') is a raw pointer to RefPtr-capable type 'RefCountable'}}
}

} // namespace attributes_not_names
