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

/* Un giro di attesa attiva (PAUSE / YIELD della CPU): per le attese di pochi microsecondi, prima di dormire */
static inline void sv_cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield");
#endif
}

/* Mutex con variabile di condizione, per le attese brevi senza scadenza (es. il lock di fase
   delle corsie di scrittura). Inizializzazione statica a zero su Windows, con sv_mx_init altrove. */
#ifdef _WIN32
  #if !defined(_WINDOWS_)
    __declspec(dllimport) int __stdcall SleepConditionVariableSRW(void** cv, void** lock, unsigned long ms, unsigned long flags);
    __declspec(dllimport) void __stdcall WakeAllConditionVariable(void** cv);
    typedef struct { void* srw; } SvMutex;
    typedef struct { void* cv; } SvCond;
  #else
    typedef struct { SRWLOCK srw; } SvMutex;
    typedef struct { CONDITION_VARIABLE cv; } SvCond;
  #endif
  static inline void sv_mx_init(SvMutex* m)       { *(void**)&m->srw = 0; }
  static inline void sv_mx_lock(SvMutex* m)       { AcquireSRWLockExclusive((void*)&m->srw); }
  static inline void sv_mx_unlock(SvMutex* m)     { ReleaseSRWLockExclusive((void*)&m->srw); }
  static inline void sv_cond_init(SvCond* c)      { *(void**)&c->cv = 0; }
  static inline void sv_cond_wait(SvCond* c, SvMutex* m) { SleepConditionVariableSRW((void*)&c->cv, (void*)&m->srw, 0xFFFFFFFFul, 0); }
  static inline void sv_cond_broadcast(SvCond* c) { WakeAllConditionVariable((void*)&c->cv); }
#else
  typedef struct { pthread_mutex_t mx; } SvMutex;
  typedef struct { pthread_cond_t cv; } SvCond;
  static inline void sv_mx_init(SvMutex* m)       { pthread_mutex_init(&m->mx, NULL); }
  /* Le sezioni protette durano meno di un microsecondo: addormentarsi nel futex e farsi risvegliare costa molto
     di più (era il 10-18% della CPU delle corsie di scrittura, P1.23). Qualche giro a vuoto prima di dormire,
     come fa già SRWLOCK su Windows */
  #define SV_MX_SPINS 200
  static inline void sv_mx_lock(SvMutex* m) {
      for (int i = 0; i < SV_MX_SPINS; i++) { if (pthread_mutex_trylock(&m->mx) == 0) return; sv_cpu_relax(); }
      pthread_mutex_lock(&m->mx);
  }
  static inline void sv_mx_unlock(SvMutex* m)     { pthread_mutex_unlock(&m->mx); }
  static inline void sv_cond_init(SvCond* c)      { pthread_cond_init(&c->cv, NULL); }
  static inline void sv_cond_wait(SvCond* c, SvMutex* m) { pthread_cond_wait(&c->cv, &m->mx); }
  static inline void sv_cond_broadcast(SvCond* c) { pthread_cond_broadcast(&c->cv); }
#endif

#endif
