/*
SCOPO: lock lettori/scrittori portabile per il motore (SRWLOCK su Windows, pthread_rwlock altrove).
       Non ricorsivo: chi lo usa in modo annidato tiene un contatore per thread (vedi db_api.c).
       Usato anche come semplice mutex (solo sv_rw_wr / sv_rw_wrunlock).
*/
#ifndef SV_PLATFORM_LOCK_H
#define SV_PLATFORM_LOCK_H

#include <stdbool.h>

#ifdef _WIN32
  #if !defined(_WINDOWS_)
    __declspec(dllimport) void __stdcall AcquireSRWLockExclusive(void** lock);
    __declspec(dllimport) void __stdcall ReleaseSRWLockExclusive(void** lock);
    __declspec(dllimport) void __stdcall AcquireSRWLockShared(void** lock);
    __declspec(dllimport) void __stdcall ReleaseSRWLockShared(void** lock);
    __declspec(dllimport) unsigned char __stdcall TryAcquireSRWLockExclusive(void** lock);
    __declspec(dllimport) unsigned char __stdcall TryAcquireSRWLockShared(void** lock);
    typedef struct { void* srw; } SvRwLock;           // SRWLOCK: un puntatore, inizializzato a zero
    #define SV_RW_LOCKP(l) (&(l)->srw)
  #else
    typedef struct { SRWLOCK srw; } SvRwLock;
    #define SV_RW_LOCKP(l) (&(l)->srw)
  #endif
  #define SV_RWLOCK_INIT { 0 }
  static inline void sv_rw_init(SvRwLock* l)     { *(void**)SV_RW_LOCKP(l) = 0; }   // (anche con windows.h: SRWLOCK è un puntatore)
  static inline void sv_rw_destroy(SvRwLock* l)  { (void)l; }
  static inline void sv_rw_rd(SvRwLock* l)       { AcquireSRWLockShared(SV_RW_LOCKP(l)); }
  static inline void sv_rw_rdunlock(SvRwLock* l) { ReleaseSRWLockShared(SV_RW_LOCKP(l)); }
  static inline void sv_rw_wr(SvRwLock* l)       { AcquireSRWLockExclusive(SV_RW_LOCKP(l)); }
  static inline void sv_rw_wrunlock(SvRwLock* l) { ReleaseSRWLockExclusive(SV_RW_LOCKP(l)); }
  static inline bool sv_rw_trywr(SvRwLock* l)     { return TryAcquireSRWLockExclusive(SV_RW_LOCKP(l)) != 0; }
  static inline bool sv_rw_tryrd(SvRwLock* l)     { return TryAcquireSRWLockShared(SV_RW_LOCKP(l)) != 0; }
#else
  #include <pthread.h>
  typedef struct { pthread_rwlock_t rw; } SvRwLock;
  #define SV_RWLOCK_INIT { PTHREAD_RWLOCK_INITIALIZER }
  // gli scrittori hanno la precedenza: un flusso continuo di letture non li blocca per sempre
  static inline void sv_rw_init(SvRwLock* l) {
      pthread_rwlockattr_t a;
      pthread_rwlockattr_init(&a);
  #ifdef __GLIBC__
      pthread_rwlockattr_setkind_np(&a, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
  #endif
      pthread_rwlock_init(&l->rw, &a);
      pthread_rwlockattr_destroy(&a);
  }
  static inline void sv_rw_destroy(SvRwLock* l) { pthread_rwlock_destroy(&l->rw); }
  static inline void sv_rw_rd(SvRwLock* l)       { pthread_rwlock_rdlock(&l->rw); }
  static inline void sv_rw_rdunlock(SvRwLock* l) { pthread_rwlock_unlock(&l->rw); }
  static inline void sv_rw_wr(SvRwLock* l)       { pthread_rwlock_wrlock(&l->rw); }
  static inline void sv_rw_wrunlock(SvRwLock* l) { pthread_rwlock_unlock(&l->rw); }
  static inline bool sv_rw_trywr(SvRwLock* l)     { return pthread_rwlock_trywrlock(&l->rw) == 0; }
  static inline bool sv_rw_tryrd(SvRwLock* l)     { return pthread_rwlock_tryrdlock(&l->rw) == 0; }
#endif

#endif
