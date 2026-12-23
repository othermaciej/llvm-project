// RUN: %clang_analyze_cc1 -analyzer-checker=alpha.webkit.UncheckedCallArgsChecker -verify %s

#include "mock-types.h"

// The stability rule of call-args-counted-owner-slot.cpp, for CheckedPtr and CheckedRef.

void consume(CheckedObj*);
void consumeRef(CheckedObj&);

template <typename T> struct [[gsl::Owner]] List {
  T& operator[](unsigned);
  T* begin();
  T* end();
};

struct __attribute__((capability("lock"))) Lock {
  void lock() __attribute__((acquire_capability()));
  void unlock() __attribute__((release_capability()));
};

struct __attribute__((scoped_lockable)) Locker {
  explicit Locker(Lock& lock) __attribute__((acquire_capability(lock)));
  ~Locker() __attribute__((release_capability()));
};

struct Aggregate {
  CheckedPtr<CheckedObj> member;
};

class Holder {
public:
  const CheckedPtr<CheckedObj>& obj() const { return m_obj; }

  void members();
  void stableForms(CheckedPtr<CheckedObj> byValue, const CheckedPtr<CheckedObj>& byRef, Aggregate aggregateParam);
  void withLocker();

  CheckedPtr<CheckedObj> m_obj;
  const CheckedPtr<CheckedObj> m_constObj;
  CheckedRef<CheckedObj> m_ref;
  const CheckedRef<CheckedObj> m_constRef;
  CheckedPtr<Holder> m_next;
  List<CheckedPtr<CheckedObj>> m_list;

  Lock m_lock;
  CheckedPtr<CheckedObj> m_guarded __attribute__((guarded_by(m_lock)));
};

void Holder::members() {
  consume(m_obj.get());
  // expected-warning@-1{{Function argument 'this->m_obj.get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}
  consume(obj().get());
  // expected-warning@-1{{Function argument 'this->obj().get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}
  consumeRef(m_ref.get());
  // expected-warning@-1{{Function argument 'this->m_ref.get()' (to 'consumeRef') is a raw reference to CheckedPtr-capable type 'CheckedObj'}}
  consume(m_next->m_obj.get());
  // expected-warning@-1{{Function argument 'this->m_next->m_obj.get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}
  consume(m_list[0].get());
  // expected-warning@-1{{Function argument 'this->m_list[0].get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}
  for (auto& item : m_list)
    consume(item.get());
  // expected-warning@-1{{Function argument 'item.get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}
  auto& alias = m_obj;
  consume(alias.get());
  // expected-warning@-1{{Function argument 'alias.get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}
  consume(m_guarded.get());
  // expected-warning@-1{{Function argument 'this->m_guarded.get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}

  // Const members of a stable object.
  consume(m_constObj.get());
  consumeRef(m_constRef.get());
  // A const member of an object reached through a reassignable slot is not stable.
  consume(m_next->m_constObj.get());
  // expected-warning@-1{{Function argument 'this->m_next->m_constObj.get()' (to 'consume') is a raw pointer to CheckedPtr-capable type 'CheckedObj'}}

  consume(CheckedPtr<CheckedObj> { m_obj }.get());
}

void Holder::stableForms(CheckedPtr<CheckedObj> byValue, const CheckedPtr<CheckedObj>& byRef, Aggregate aggregateParam) {
  CheckedPtr<CheckedObj> local = m_obj;
  consume(local.get());
  consume(byValue.get());
  consume(byRef.get());
  consume(aggregateParam.member.get());

  Aggregate aggregate;
  consume(aggregate.member.get());
  List<CheckedPtr<CheckedObj>> list;
  consume(list[0].get());
  for (auto& item : list)
    consume(item.get());
}

void Holder::withLocker() {
  Locker locker { m_lock };
  consume(m_guarded.get());
}
