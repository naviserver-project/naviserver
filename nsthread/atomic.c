/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Copyright (C) 2026 Gustaf Neumann
 */

#include "thread.h"

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32Init --
 *
 *      Initialize an atomic integer with the specified value. This
 *      function must be called before the object is made accessible to
 *      other threads. It is not intended to race with exchange, store,
 *      or other initialization operations on the same object.
 *
 *      On platforms without native atomic operations, this also
 *      initializes the mutex used by the fallback implementation.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Initializes atomicPtr and, when necessary, its fallback
 *      synchronization state.
 *
 *----------------------------------------------------------------------
 */
void
Ns_AtomicUint32Init(Ns_AtomicUint32 *atomicPtr, uint32_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    atomicPtr->value = (LONG)value;

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    __atomic_store_n(&atomicPtr->value, value, __ATOMIC_RELAXED);
#else
    Ns_MutexInit(&atomicPtr->lock);
    Ns_MutexSetName(&atomicPtr->lock, "atomic");
    atomicPtr->value = value;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32Destroy --
 *
 *      Release resources associated with an initialized atomic
 *      unsigned 32-bit integer.
 *
 *      The caller must ensure that no thread is accessing atomicPtr and
 *      that no concurrent atomic operation can begin. The value must
 *      have been initialized with Ns_AtomicUint32Init().
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Destroys the fallback mutex on platforms without native atomic
 *      operations. On platforms using MSVC interlocked operations or
 *      GNU atomic builtins, this function performs no operation. It
 *      does not free atomicPtr or its enclosing object.
 *
 *----------------------------------------------------------------------
 */
void
Ns_AtomicUint32Destroy(Ns_AtomicUint32 *atomicPtr)
{
#if !defined(NS_ATOMIC_MUTEX_FALLBACK) && (defined(_MSC_VER) || defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS))
    (void)atomicPtr;
#else
    Ns_MutexDestroy(&atomicPtr->lock);
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32ExchangeRelaxed --
 *
 *      Atomically replace the value held by atomicPtr and return its
 *      previous value. Concurrent exchange and store operations on the
 *      same object participate in a single atomic modification order.
 *
 *      The operation has relaxed memory-ordering semantics: it provides
 *      atomicity for this object but does not publish, acquire, or order
 *      accesses to unrelated memory. Callers must use appropriate queue
 *      locks or other synchronization when the value is associated with
 *      additional shared state.
 *
 *      Some platform implementations, such as MSVC interlocked operations
 *      or the mutex fallback, may provide stronger ordering than required
 *      by this interface.
 *
 * Results:
 *      Returns the value held by atomicPtr immediately before the
 *      exchange.
 *
 * Side effects:
 *      Replaces the value stored in atomicPtr.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32ExchangeRelaxed(Ns_AtomicUint32 *atomicPtr, uint32_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint32_t)InterlockedExchange(&atomicPtr->value,
                                              (LONG)value);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_exchange_n(&atomicPtr->value,
                               value,
                               __ATOMIC_RELAXED);

#else
    uint32_t previous;

    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value = value;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32StoreRelaxed --
 *
 *      Atomically store the specified value in atomicPtr.
 *
 *      The operation has relaxed memory-ordering semantics: it provides
 *      an indivisible store and participates in the modification order
 *      of this atomic object, but does not publish or order accesses to
 *      unrelated memory. Additional shared state requires its own
 *      synchronization.
 *
 *      Some platform implementations may provide stronger ordering than
 *      the relaxed semantics required by this interface.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Replaces the value stored in atomicPtr.
 *
 *----------------------------------------------------------------------
 */
void
Ns_AtomicUint32StoreRelaxed(Ns_AtomicUint32 *atomicPtr, uint32_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    (void)InterlockedExchange(&atomicPtr->value, (LONG)value);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    __atomic_store_n(&atomicPtr->value,
                     value,
                     __ATOMIC_RELAXED);

#else
    Ns_MutexLock(&atomicPtr->lock);
    atomicPtr->value = value;
    Ns_MutexUnlock(&atomicPtr->lock);
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32LoadRelaxed --
 *
 *      Atomically read the current value of the specified atomic integer.
 *
 *      The operation has relaxed memory-ordering semantics: it provides
 *      an indivisible read participating in the modification order of
 *      this atomic object, but does not acquire, publish, or order accesses
 *      to unrelated memory. Callers must use queue locks or another
 *      synchronization mechanism when the value governs additional shared
 *      state.
 *
 *      The object must have been initialized with Ns_AtomicUint32Init()
 *      before this function is called.
 *
 * Results:
 *      Returns the current value of the atomic integer.
 *
 * Side effects:
 *      None for native atomic implementations. On platforms without native
 *      atomic operations, temporarily acquires the fallback mutex associated
 *      with the object.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32LoadRelaxed(Ns_AtomicUint32 *atomicPtr)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint32_t)InterlockedCompareExchange(&atomicPtr->value, 0, 0);
#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_load_n(&atomicPtr->value, __ATOMIC_RELAXED);
#else
    uint32_t value;

    Ns_MutexLock(&atomicPtr->lock);
    value = atomicPtr->value;
    Ns_MutexUnlock(&atomicPtr->lock);

    return value;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32FetchOrRelaxed --
 *
 *      Atomically replace the current value with the bitwise OR of the
 *      current value and the specified mask.
 *
 *      The operation has relaxed memory-ordering semantics. It provides
 *      atomicity and participates in the modification order of this
 *      object, but does not publish or order accesses to unrelated
 *      memory.
 *
 * Results:
 *      Returns the value immediately before the bitwise OR operation.
 *
 * Side effects:
 *      Updates the atomic integer. On platforms without native atomic
 *      operations, temporarily acquires the object's fallback mutex.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32FetchOrRelaxed(Ns_AtomicUint32 *atomicPtr, uint32_t mask)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint32_t)InterlockedOr(&atomicPtr->value, (LONG)mask);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_fetch_or(&atomicPtr->value,
                             mask,
                             __ATOMIC_RELAXED);

#else
    uint32_t previous;

    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value |= mask;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32FetchAndRelaxed --
 *
 *      Atomically replace the current value with the bitwise AND of the
 *      current value and the specified mask.
 *
 *      The operation has relaxed memory-ordering semantics. It provides
 *      atomicity and participates in the modification order of this
 *      object, but does not publish or order accesses to unrelated
 *      memory.
 *
 * Results:
 *      Returns the value immediately before the bitwise AND operation.
 *
 * Side effects:
 *      Updates the atomic integer. On platforms without native atomic
 *      operations, temporarily acquires the object's fallback mutex.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32FetchAndRelaxed(Ns_AtomicUint32 *atomicPtr, uint32_t mask)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint32_t)InterlockedAnd(&atomicPtr->value, (LONG)mask);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_fetch_and(&atomicPtr->value,
                              mask,
                              __ATOMIC_RELAXED);

#else
    uint32_t previous;

    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value &= mask;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32LoadAcquire --
 *
 *      Atomically read the current value of the specified atomic
 *      integer with acquire memory-ordering semantics.
 *
 *      When this operation observes a value written by a release store
 *      on the same object, all memory accesses preceding that release
 *      become visible to the calling thread. This operation is therefore
 *      suitable for consuming state published through an atomic flag.
 *
 *      The object must have been initialized with
 *      Ns_AtomicUint32Init() before this function is called.
 *
 * Results:
 *      Returns the current value of the atomic integer.
 *
 * Side effects:
 *      None for native atomic implementations. On platforms without
 *      native atomic operations, temporarily acquires the fallback
 *      mutex associated with the object.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32LoadAcquire(Ns_AtomicUint32 *atomicPtr)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    /*
     * InterlockedCompareExchange provides ordering stronger than the
     * acquire semantics required by this interface.
     */
    return (uint32_t)InterlockedCompareExchange(&atomicPtr->value, 0, 0);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_load_n(&atomicPtr->value, __ATOMIC_ACQUIRE);

#else
    uint32_t value;

    /*
     * Lock acquisition and release provide ordering stronger than a
     * native acquire load.
     */
    Ns_MutexLock(&atomicPtr->lock);
    value = atomicPtr->value;
    Ns_MutexUnlock(&atomicPtr->lock);

    return value;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32StoreRelease --
 *
 *      Atomically store the specified value in the atomic integer with
 *      release memory-ordering semantics.
 *
 *      All memory accesses preceding this operation become visible to
 *      a thread that subsequently observes the stored value through an
 *      acquire operation on the same object. This operation is therefore
 *      suitable for publishing associated shared state through an atomic
 *      flag.
 *
 *      The object must have been initialized with
 *      Ns_AtomicUint32Init() before this function is called.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Replaces the value stored in atomicPtr. On platforms without
 *      native atomic operations, temporarily acquires the fallback
 *      mutex associated with the object.
 *
 *----------------------------------------------------------------------
 */
void
Ns_AtomicUint32StoreRelease(Ns_AtomicUint32 *atomicPtr, uint32_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    /*
     * InterlockedExchange provides ordering stronger than the release
     * semantics required by this interface.
     */
    (void)InterlockedExchange(&atomicPtr->value, (LONG)value);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    __atomic_store_n(&atomicPtr->value, value, __ATOMIC_RELEASE);

#else
    /*
     * The mutex provides ordering stronger than a native release store.
     */
    Ns_MutexLock(&atomicPtr->lock);
    atomicPtr->value = value;
    Ns_MutexUnlock(&atomicPtr->lock);
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32FetchOrRelease --
 *
 *      Atomically replace the current value with the bitwise OR of the
 *      current value and the specified mask, returning the previous value.
 *
 *      The operation has release memory-ordering semantics. All memory
 *      accesses preceding this operation become visible to a thread that
 *      subsequently observes the updated value through an acquire operation
 *      on the same atomic object.
 *
 *      Some platform implementations, such as MSVC interlocked operations
 *      or the mutex fallback, may provide stronger ordering than required
 *      by this interface.
 *
 * Results:
 *      Returns the value held by atomicPtr immediately before the bitwise
 *      OR operation.
 *
 * Side effects:
 *      Updates the atomic integer. On platforms without native atomic
 *      operations, temporarily acquires the object's fallback mutex.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32FetchOrRelease(Ns_AtomicUint32 *atomicPtr, uint32_t mask)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint32_t)InterlockedOr(&atomicPtr->value, (LONG)mask);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_fetch_or(&atomicPtr->value,
                             mask,
                             __ATOMIC_RELEASE);

#else
    uint32_t previous;

    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value |= mask;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32FetchAndRelease --
 *
 *      Atomically replace the current value with the bitwise AND of the
 *      current value and the specified mask, returning the previous value.
 *
 *      The operation has release memory-ordering semantics. All memory
 *      accesses preceding this operation become visible to a thread that
 *      subsequently observes the updated value through an acquire operation
 *      on the same atomic object.
 *
 *      Some platform implementations, such as MSVC interlocked operations
 *      or the mutex fallback, may provide stronger ordering than required
 *      by this interface.
 *
 * Results:
 *      Returns the value held by atomicPtr immediately before the bitwise
 *      AND operation.
 *
 * Side effects:
 *      Updates the atomic integer. On platforms without native atomic
 *      operations, temporarily acquires the object's fallback mutex.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32FetchAndRelease(Ns_AtomicUint32 *atomicPtr, uint32_t mask)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint32_t)InterlockedAnd(&atomicPtr->value, (LONG)mask);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_fetch_and(&atomicPtr->value,
                              mask,
                              __ATOMIC_RELEASE);

#else
    uint32_t previous;

    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value &= mask;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32FetchAddRelaxed --
 *
 *      Atomically add value to the unsigned 32-bit integer referenced
 *      by atomicPtr.
 *
 *      This operation uses relaxed memory ordering. It guarantees atomic
 *      modification of the value but does not establish synchronization
 *      with other memory accesses.
 *
 * Results:
 *      The value held by atomicPtr before the addition.
 *
 * Side effects:
 *      Updates the value referenced by atomicPtr. Unsigned overflow wraps
 *      modulo UINT32_MAX + 1.
 *
 *----------------------------------------------------------------------
 */
uint32_t
Ns_AtomicUint32FetchAddRelaxed(Ns_AtomicUint32 *atomicPtr, uint32_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    /*
     * InterlockedExchangeAdd() provides stronger ordering than relaxed,
     * but MSVC does not provide a portable weaker variant for all
     * supported targets.
     */
    return (uint32_t)InterlockedExchangeAdd(&atomicPtr->value,
                                            (LONG)value);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_fetch_add(&atomicPtr->value,
                              value,
                              __ATOMIC_RELAXED);

#else
    uint32_t previous;

    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value += value;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32FetchSubAcqRel --
 *
 *      Atomically subtract value from the unsigned 32-bit integer
 *      referenced by atomicPtr.
 *
 *      This operation uses acquire-release memory ordering. Prior writes
 *      by the current thread are published by the release part, while the
 *      acquire part makes writes published through the same atomic object
 *      visible to the thread performing this operation.
 *
 * Results:
 *      The value held by atomicPtr before the subtraction.
 *
 * Side effects:
 *      Updates the value referenced by atomicPtr. The caller must prevent
 *      unintended unsigned underflow.
 *
 *----------------------------------------------------------------------
 */

uint32_t
Ns_AtomicUint32FetchSubAcqRel(Ns_AtomicUint32 *atomicPtr, uint32_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    /*
     * InterlockedExchangeAdd() is a full-barrier operation and therefore
     * provides at least acquire-release ordering. Form the negative
     * increment using unsigned arithmetic to avoid signed negation
     * overflow for LONG_MIN.
     */
    const LONG delta = (LONG)(0u - value);

    return (uint32_t)InterlockedExchangeAdd(&atomicPtr->value, delta);

#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_fetch_sub(&atomicPtr->value,
                              value,
                              __ATOMIC_ACQ_REL);

#else
    uint32_t previous;

    /*
     * The mutex provides stronger synchronization than acquire-release
     * ordering.
     */
    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value -= value;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint32DecrIfPositiveRelaxed --
 *
 *      Atomically decrement a nonzero counter. Relaxed ordering is
 *      sufficient for counters that do not publish other state.
 *
 * Results:
 *      True if decremented, false if the counter was zero.
 *
 * Side effects:
 *      Does not allow the counter to wrap below zero.
 *
 *----------------------------------------------------------------------
 */
bool
Ns_AtomicUint32DecrIfPositiveRelaxed(Ns_AtomicUint32 *atomicPtr)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    uint32_t value = (uint32_t)InterlockedCompareExchange(&atomicPtr->value, 0, 0);

    while (value != 0u) {
        uint32_t previous = (uint32_t)InterlockedCompareExchange(&atomicPtr->value,
                                                                (LONG)(value - 1u),
                                                                (LONG)value);
        if (previous == value) {
            return true;
        }
        value = previous;
    }
    return false;
#elif defined(HAVE_GNU_ATOMIC_UINT32_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    uint32_t value = __atomic_load_n(&atomicPtr->value, __ATOMIC_RELAXED);

    while (value != 0u) {
        if (__atomic_compare_exchange_n(&atomicPtr->value, &value, value - 1u,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return true;
        }
    }
    return false;
#else
    bool decremented;

    Ns_MutexLock(&atomicPtr->lock);
    decremented = (atomicPtr->value != 0u);
    if (decremented) {
        atomicPtr->value--;
    }
    Ns_MutexUnlock(&atomicPtr->lock);
    return decremented;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint64Init --
 *
 *      Initialize before publishing the object to other threads. On platforms
 *      without native 64-bit atomics, also initialize the fallback mutex.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Initializes the value and fallback synchronization state.
 *
 *----------------------------------------------------------------------
 */
void
Ns_AtomicUint64Init(Ns_AtomicUint64 *atomicPtr, uint64_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    atomicPtr->value = (LONG64)value;
#elif defined(HAVE_GNU_ATOMIC_UINT64_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    __atomic_store_n(&atomicPtr->value, value, __ATOMIC_RELAXED);
#else
    Ns_MutexInit(&atomicPtr->lock);
    Ns_MutexSetName(&atomicPtr->lock, "atomic64");
    atomicPtr->value = value;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint64Destroy --
 *
 *      Release fallback resources after all access to the object has ceased.
 *      The object must have been initialized with Ns_AtomicUint64Init().
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Destroys the fallback mutex; no operation for native implementations.
 *
 *----------------------------------------------------------------------
 */
void
Ns_AtomicUint64Destroy(Ns_AtomicUint64 *atomicPtr)
{
#if !defined(NS_ATOMIC_MUTEX_FALLBACK) && (defined(_MSC_VER) || defined(HAVE_GNU_ATOMIC_UINT64_BUILTINS))
    (void)atomicPtr;
#else
    Ns_MutexDestroy(&atomicPtr->lock);
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint64FetchAddRelaxed --
 *
 *      Atomically add value, with unsigned wraparound modulo 2^64. Relaxed
 *      ordering does not synchronize accesses to unrelated memory. MSVC and
 *      mutex implementations may provide stronger ordering.
 *
 * Results:
 *      The value immediately before the addition.
 *
 * Side effects:
 *      Updates the initialized atomic integer.
 *
 *----------------------------------------------------------------------
 */
uint64_t
Ns_AtomicUint64FetchAddRelaxed(Ns_AtomicUint64 *atomicPtr, uint64_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint64_t)InterlockedExchangeAdd64(&atomicPtr->value, (LONG64)value);
#elif defined(HAVE_GNU_ATOMIC_UINT64_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_fetch_add(&atomicPtr->value, value, __ATOMIC_RELAXED);
#else
    uint64_t previous;

    Ns_MutexLock(&atomicPtr->lock);
    previous = atomicPtr->value;
    atomicPtr->value += value;
    Ns_MutexUnlock(&atomicPtr->lock);

    return previous;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint64FetchSubRelaxed --
 *
 *      Subtract modulo 2^64 and return the previous value. Use unsigned
 *      negation to share the relaxed fetch-add implementation on all
 *      platforms, including the mutex fallback.
 *
 *----------------------------------------------------------------------
 */
uint64_t
Ns_AtomicUint64FetchSubRelaxed(Ns_AtomicUint64 *atomicPtr, uint64_t value)
{
    return Ns_AtomicUint64FetchAddRelaxed(atomicPtr, 0u - value);
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint64LoadRelaxed --
 *
 *      Read an initialized atomic integer without synchronizing unrelated
 *      memory. MSVC and mutex implementations may provide stronger ordering.
 *
 * Results:
 *      The current value.
 *
 * Side effects:
 *      Temporarily acquires the fallback mutex where needed.
 *
 *----------------------------------------------------------------------
 */
uint64_t
Ns_AtomicUint64LoadRelaxed(Ns_AtomicUint64 *atomicPtr)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint64_t)InterlockedCompareExchange64(&atomicPtr->value, 0, 0);
#elif defined(HAVE_GNU_ATOMIC_UINT64_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_load_n(&atomicPtr->value, __ATOMIC_RELAXED);
#else
    uint64_t value;

    Ns_MutexLock(&atomicPtr->lock);
    value = atomicPtr->value;
    Ns_MutexUnlock(&atomicPtr->lock);

    return value;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint64LoadAcquire --
 *
 *      Read an initialized atomic integer with acquire ordering. Observing
 *      a release store also acquires the state published by that store.
 *
 * Results:
 *      The current value.
 *
 * Side effects:
 *      Temporarily acquires the fallback mutex where native atomics are
 *      unavailable.
 *
 *----------------------------------------------------------------------
 */
uint64_t
Ns_AtomicUint64LoadAcquire(Ns_AtomicUint64 *atomicPtr)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return (uint64_t)InterlockedCompareExchange64(&atomicPtr->value, 0, 0);
#elif defined(HAVE_GNU_ATOMIC_UINT64_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    return __atomic_load_n(&atomicPtr->value, __ATOMIC_ACQUIRE);
#else
    uint64_t value;

    Ns_MutexLock(&atomicPtr->lock);
    value = atomicPtr->value;
    Ns_MutexUnlock(&atomicPtr->lock);
    return value;
#endif
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_AtomicUint64StoreRelease --
 *
 *      Publish a value through an initialized atomic integer with release
 *      ordering, for consumers using Ns_AtomicUint64LoadAcquire().
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Replaces the value, temporarily acquiring the fallback mutex where
 *      native atomics are unavailable.
 *
 *----------------------------------------------------------------------
 */
void
Ns_AtomicUint64StoreRelease(Ns_AtomicUint64 *atomicPtr, uint64_t value)
{
#if defined(_MSC_VER) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    (void)InterlockedExchange64(&atomicPtr->value, (LONG64)value);
#elif defined(HAVE_GNU_ATOMIC_UINT64_BUILTINS) && !defined(NS_ATOMIC_MUTEX_FALLBACK)
    __atomic_store_n(&atomicPtr->value, value, __ATOMIC_RELEASE);
#else
    Ns_MutexLock(&atomicPtr->lock);
    atomicPtr->value = value;
    Ns_MutexUnlock(&atomicPtr->lock);
#endif
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
