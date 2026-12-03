/**************************************************************************/
/*                                                                        */
/*                                 OCaml                                  */
/*                                                                        */
/*             KC Sivaramakrishnan, FP Launchpad, IIT Madras              */
/*                                                                        */
/*   Copyright 2026 FP Launchpad, IIT Madras                              */
/*                                                                        */
/*   All rights reserved.  This file is distributed under the terms of    */
/*   the GNU Lesser General Public License version 2.1, with the          */
/*   special exception on linking described in the file LICENSE.          */
/*                                                                        */
/**************************************************************************/

/* C glue between the OCaml runtime and the in-tree MMTk binding.
   Compiled into both the bytecode and native runtimes (a COMMON source). */

#define CAML_INTERNALS

#include <stdlib.h>
#include <time.h>
#include <stdio.h>
#include <string.h>

#include "caml/config.h"
/* Platform headers: the quiesce poll sleep is POSIX nanosleep, or Sleep()
   on Windows. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif
#if defined(__APPLE__) || defined(__GLIBC__)
#include <execinfo.h>   /* backtrace: RUNNING-set detector diagnostics */
#endif
#ifndef _WIN32
#include <pthread.h>    /* pthread_self, pthread_atfork */
#endif

/* The MMTk glue is compiled into both the bytecode and native runtimes. The few
   bytecode-interpreter-specific bits (caml_mmtk_alloc_small) are harmless when
   linked into native code (unused). */

#include "caml/mlvalues.h"
#include "caml/custom.h"
#include "caml/domain_state.h"
#include "caml/domain.h"
#include "caml/startup_aux.h"   /* caml_params->max_domains */
#include "caml/fiber.h"
#include "caml/fail.h"
#include "caml/finalise.h"
#include "caml/misc.h"
#include "caml/roots.h"
#include "caml/signals.h"
#include "caml/weak.h"
#include "caml/mmtk.h"
#include "caml/osdeps.h"   /* caml_time_counter: monotonic nanoseconds */

/* The in-tree MMTk binding's C ABI (gc/mmtk/include/mmtk_ocaml.h). */
#include "../gc/mmtk/include/mmtk_ocaml.h"

/* Link anchor -- force roots.o into the link. The MMTk binding (Rust staticlib,
   scanning.rs) calls caml_do_roots for per-domain root scanning, but with the
   stock GC removed no C code references it anymore. The link line lists
   libcamlrun/libasmrun before the staticlib, so without a C-side reference the
   linker never pulls roots.o out of the archive and fails with "undefined
   reference to caml_do_roots". mmtk.o is always linked (the C runtime calls
   caml_mmtk_*), so referencing caml_do_roots here forces roots.o to be pulled.
   */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((used))
#endif
static void (*const caml_mmtk_link_anchor)(void) =
  (void (*)(void)) caml_do_roots;

/* Collection-suppression counter (see caml/mmtk.h, runtime/intern.c). MMTk's
   gc_trigger consults caml_mmtk_collection_enabled() via the binding's
   VMCollection::is_collection_enabled; while the count is non-zero no
   collection is triggered. Atomic because concurrent domains may bracket their
   own unmarshals and gc_trigger reads it from other mutator threads. */
static atomic_uintnat caml_mmtk_gc_disabled;

void caml_mmtk_disable_collection(void)
{
  atomic_fetch_add(&caml_mmtk_gc_disabled, 1);
}

void caml_mmtk_enable_collection(void)
{
  atomic_fetch_sub(&caml_mmtk_gc_disabled, 1);
}

int caml_mmtk_collection_enabled(void)
{
  return atomic_load(&caml_mmtk_gc_disabled) == 0;
}

/* Native TLAB / nursery-aliasing: MMTk owns the nursery too. The inlined native
   fast-path bumps an MMTk Immix block (handed over by mmtk_ocaml_refill_tlab);
   when it is exhausted the runtime refills another block instead of running a
   minor GC. No OCaml minor GC, no promotion -- every object is an MMTk object
   from birth. Set for native code at domain init; requires an Immix-family plan
   (Immix/StickyImmix/GenImmix). Read on the allocation slow path, so a plain
   int. */
int caml_mmtk_tlab = 0;
static int caml_mmtk_refill_tlab_impl(caml_domain_state *dom, mlsize_t whsize,
                                      int at_bind);

static int caml_mmtk_initialised = 0;

/* Whether the active plan collects (anything but NoGC). NoGC must NOT start
   collection: forcing a GC it cannot perform would spin/fail. */
static int caml_mmtk_collects = 0;
/* Whether the active plan is generational (needs the mutator write barrier).
   Read on every mutable pointer write, so keep it a plain int. */
static int caml_mmtk_generational = 0;
/* Whether the active plan is the concurrent collector (ConcurrentImmix), which
   needs the SATB (snapshot-at-the-beginning) deletion write barrier. Read on
   every mutable pointer write, so keep it a plain int. */
static int caml_mmtk_concurrent = 0;
/* Whether the active plan (LXR) uses the coalescing field-logging write barrier
   for reference counting. Like the SATB barrier, the per-slot pre-store hook in
   caml_modify routes to the mutator's installed barrier (a FieldBarrier for
   LXR) via mmtk_ocaml_satb_barrier, which logs the field + buffers the RC
   inc/dec. */
static int caml_mmtk_field_log = 0;
/* Whether continuation resumes need caml_mmtk_cont_resumed (LXR). Read by
   caml_continuation_use_noexc on every resume, so the other plans pay one
   load and no call. */
int caml_mmtk_cont_resume_hook = 0;
static int caml_mmtk_collection_started = 0;

/* Set in the child of a fork() (any fork: Unix.fork, the AFL fork server,
   the debugger's checkpoint fork, or a fork from C code), by a pthread_atfork
   handler registered in caml_mmtk_init. MMTk's GC worker threads do not
   survive fork, so the child can never run a collection (GH issue 33). Until
   fork is supported, explicit Gc requests in the child return without
   collecting and without touching MMTk's scheduler (a worker may have held
   its lock at the fork), and block_for_gc does not wait for a pending request
   (the binding's park_until_resumed reads this flag): such a request never
   becomes a pause, so waiting for it would hang the child at its first
   allocation-triggered collection. The child's heap stays usable up to its
   current size; it just never collects. Written once, in the child, before
   fork() returns there. */
static atomic_uintnat caml_mmtk_forked_child = 0;

#ifndef _WIN32
static void caml_mmtk_atfork_child(void)
{
  atomic_store_relaxed(&caml_mmtk_forked_child, 1);
}
#endif

int caml_mmtk_in_forked_child(void)
{
  return atomic_load_relaxed(&caml_mmtk_forked_child);
}

/* M6: MMTk-native weak-reference / ephemeron / finaliser processing via the
   binding's Scanning::process_weak_refs (weak refs clear, ephemeron data
   releases on dead keys, Gc.finalise/finalise_last + custom-block finalizers
   run). Now ON by default; set MMTK_WEAK_REFS=0 to fall back to the
   conservative caml_mmtk_scan_ephe_roots scheme (keep the whole ephemeron graph
   alive -- never clears). The opt-out is transitional, to be removed with the
   conservative scheme in M9 stage 3. See gc/mmtk/NOTES.md. */
int caml_mmtk_weak_refs = 1;
/* MMTK_POLL_DEBUG: trace TLAB refills from the allocation slow path and
   the poll path. Read once at init; both sites fire on hot paths, where a
   getenv per call scanned the whole environment every time. */
int caml_mmtk_poll_debug = 0;
/* MMTK_CUSTOM_GC_BYTES: off-heap custom-block bytes per starter collection
   (see caml_mmtk_custom_mem_pressure). Read once at init. Default 64 MiB:
   strictly dominates the nursery-sized 16 MiB batch on the frame-pool macro
   bench (wall 235 s -> 96 s and peak RSS 604 -> 574 MB single-worker; the
   extra starts freed nothing because mature customs only release at
   fulls). */
static size_t caml_mmtk_custom_gc_bytes = (size_t)64 << 20;

/* Objects this size (bytes) or larger are routed to MMTk's large object
 * space. Conservative: smaller than the smallest line/block in collecting
 * plans, so it is also correct for Immix later. */
#define CAML_MMTK_LOS_THRESHOLD (16 * 1024)

/* AllocationSemantics codes shared with the Rust ABI (see api.rs). */
#define CAML_MMTK_SEM_DEFAULT   0
#define CAML_MMTK_SEM_LOS       2

static size_t caml_mmtk_los_threshold = CAML_MMTK_LOS_THRESHOLD;
/* MMTK_MEDIUM_NONMOVING=1: route "medium" objects (>= 2056 B = stock's
   Max_young_wosize boundary, < the LOS threshold) to the NonMoving space -
   with the marksweep_as_nonmoving build this is a swept FREE-LIST space,
   i.e. size-class pools: stock OCaml's placement for exactly this size band
   (stock allocates >Max_young_wosize blocks straight into major-heap pools).
   Bump placement for these objects is chaotically pitch-sensitive (matmul
   regimes measured at 57M..903M LLC-loads across layouts); pools are the
   robust fix. ON by default (measured, wpret2 battery + overflow-block
   line-phase rotation in the Immix allocator): matmul reaches the vanilla
   LLC floor (58M) and goes nursery-independent at 1.05-1.08x vanilla
   (knob-off swings 1.25-1.89x with nursery size and draws an
   alignment-lottery promoted layout); bt/kb/LU byte- and cycle-neutral.
   This is stock's Max_young_wosize law: the medium band never transits
   the minor heap. Default ON for Bactrian only (set at init once the plan
   is known): other plans map the NonMoving semantic to the common
   mark-sweep space, a placement not yet measured on them.
   MMTK_MEDIUM_NONMOVING=0/1 overrides either way. */
static int caml_mmtk_medium_nonmoving = 0;
#define CAML_MMTK_SEM_NONMOVING 6
/* MMTK_TEST_MALLOC_MEDIUM=1 - MEASUREMENT INSTRUMENT ONLY, NEVER a default.
   Allocates >=2056B blocks via plain malloc as OUT-OF-HEAP (foreign) objects:
   the GC never traces, moves, or frees them (they leak). This gives Bactrian
   byte-for-byte glibc placement for the medium band - the causal test for
   the matmul residual (SHAPE.md round 18): if exact-fit malloc placement is
   the mechanism, the W gap must collapse under this knob. Only sound for
   workloads whose medium objects carry no outgoing heap pointers that the
   GC must trace (matmul: int arrays; 0 GCs at the operating point). */
static int caml_mmtk_test_malloc_medium = 0;
/* Pitch jitter is ON by default (6 bits = 0..63 line pads before >=2KB bump
   allocations). Measured 2026-08-08 (SHAPE.md W-night): removes matmul-768's
   12x LLC-load set-aliasing (739M -> 69M, vanilla 57M), improves the benign
   pitch too (mm800 140M -> 72M), and is neutral on every other panel bench
   (fillers only precede >=2KB allocations). Output-parity gates passed on the
   full panel + par_binarytrees d=4. MMTK_ALLOC_JITTER=0 disables. */
static int caml_mmtk_alloc_jitter = 6;
static _Atomic uint64_t caml_mmtk_jitter_state = 0x9E3779B97F4A7C15ull;
static _Atomic uint64_t caml_mmtk_jitter_fills = 0;
/* MMTK_TLAB_PREFETCH=1: on each TLAB refill, software-prefetch the fresh
   block with write intent - top 1 KiB into L1, the rest into L2. Rationale
   (SHAPE.md W-night round 3b): the residual W-tax is allocation-frontier
   STORE stalls - bump stores into never-touched cold lines drain through the
   store buffer at RFO latency (mutator loads hit L1 at 98.9%, yet
   stalls_mem_any doubles vs vanilla). OCaml bumps DOWNWARD from young_end,
   so warming proceeds top-down to match store order. */
static int caml_mmtk_tlab_prefetch = 0;

/* --------------------------------------------------------------------------
   D1 mutator-side GC time (MMTK_MUTATOR_GC_TIME=1).

   The D1 CPU-budget comparison needs GC work attributed the same way on both
   runtimes. Vanilla runs ALL of its GC on the mutator, and its runtime_events
   spans capture it there. Under MMTk, per-thread attribution captures only the
   worker pool: the GC work the MUTATOR does - write barriers, TLAB refills,
   LOS allocations - lands in the mutator bucket and flatters MMTk. Measured on
   church (binarytrees-20): the identical program's "mutator" CPU is 2.5 s under
   MMTk vs 1.65 s under vanilla - that ~0.9 s IS this uncounted GC work.

   So: time the mutator-side GC entry points, report at exit, and let the
   harness add this to worker CPU (G) and subtract it from mutator CPU (W).
   All such work funnels through the helpers in this file - native code makes
   no other GC-related C calls - so wrapping them here is complete.

   Mechanics. TSC pairs (~20 ns/pair), accumulated in PER-DOMAIN plain u64
   slots (each domain writes only its own; no atomics on the hot path), summed
   at exit and converted via a monotonic-clock calibration of the TSC rate.
   Off = one predictable branch per call; armed only by MMTK_MUTATOR_GC_TIME.

   The park subtraction is load-bearing: a TLAB refill or LOS allocation can
   BLOCK FOR AN ENTIRE GC (its block acquisition polls, which can trigger a
   collection and park the mutator). TSC measures wall cycles, and a parked
   thread burns wall time but no CPU - without the subtraction a single
   blocking refill would book a whole multi-ms pause as mutator GC *CPU*. The
   alloc wrappers therefore subtract whatever caml_mmtk_park accumulated inside
   their window. Blocked time is D3's business (the pause log), not D1's.

   The counter's unit does not matter: caml_mut_gc_dump calibrates it against
   the monotonic clock. x86-64 uses the TSC, AArch64 the virtual counter
   (cntvct_el0, fixed frequency), anything else the portable monotonic clock
   (coarser, ~20-30 ns per read). */
#if defined(__x86_64__) || defined(_M_X64)
#  if defined(_MSC_VER)
#    include <intrin.h>
#  else
#    include <x86intrin.h>
#  endif
#  define MUT_GC_TSC() __rdtsc()
#  define MUT_GC_TSC_KIND "x86-64 TSC"
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
static inline uint64_t caml_mmtk_cntvct(void)
{
  uint64_t v;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
  return v;
}
#  define MUT_GC_TSC() caml_mmtk_cntvct()
#  define MUT_GC_TSC_KIND "AArch64 virtual counter"
#else
#  define MUT_GC_TSC() caml_time_counter()
#  define MUT_GC_TSC_KIND "monotonic clock"
#endif
/* One slot per domain, indexed by the domain id and sized from the
   configured maximum domain count (OCAMLRUNPARAM d) when the instrument is
   armed, so no two domains ever share a slot: each domain writes only its
   own plain u64 and the exit-time dump reads them all after the fact. */

/* Write-intent prefetch of one cache line (locality 3 = keep in L1, 2 = L2).
   GCC/Clang have the builtin on every architecture; MSVC gets the SSE or
   ARM64 intrinsic; anything else is a no-op. */
#if defined(__GNUC__) || defined(__clang__)
#  define CAML_MMTK_PREFETCH_W(addr, locality) \
     __builtin_prefetch((addr), 1, (locality))
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#  include <xmmintrin.h>
#  define CAML_MMTK_PREFETCH_W(addr, locality) \
     _mm_prefetch((const char *)(addr), _MM_HINT_T1)
#elif defined(_MSC_VER) && defined(_M_ARM64)
#  include <intrin.h>
#  define CAML_MMTK_PREFETCH_W(addr, locality) __prefetch((const void *)(addr))
#else
#  define CAML_MMTK_PREFETCH_W(addr, locality) ((void)(addr))
#endif

/* Sleep for a short interval (quiesce poll). */
static void caml_mmtk_sleep_us(unsigned us)
{
#ifdef _WIN32
  Sleep((us + 999) / 1000);
#else
  struct timespec ts;
  ts.tv_sec = (time_t)(us / 1000000u);
  ts.tv_nsec = (long)(us % 1000000u) * 1000L;
  nanosleep(&ts, NULL);
#endif
}
static int caml_mut_gc_timing = 0;
/* C-side barrier pre-filter (MMTK_FAST_BARRIER=1). A slot whose old
   value is young was logged when that young value was stored (the nursery is
   empty after every minor GC), so the region barrier can skip it. The SATB
   barrier needs no call while no marking cycle is open, nor for an immediate
   or young old value (young referents are post-snapshot). The flag mirrors
   the plan's marking state, which only flips inside stop-the-world pauses.
   MMTK_BAR_DIAG=1 counts what the filter sees and prints it at exit. */
int caml_mmtk_fast_barrier = 0;
uintnat caml_mmtk_young_lo, caml_mmtk_young_hi;
static const _Atomic unsigned char *caml_mmtk_marking_flag;
static int caml_bar_diag = 0;
/* Diagnostic counters: bumped by every domain, so atomic (relaxed). */
static atomic_uintnat bd_satb, bd_satb_idle, bd_satb_young;
atomic_uintnat caml_mmtk_bd_region, caml_mmtk_bd_region_skip,
  caml_mmtk_bd_region_slot;
static atomic_uintnat bd_satb_slot;
#define BD_INC(c) Mmtk_bd_inc(c)
#define BD_GET(c) \
  ((unsigned long) atomic_load_explicit(&(c), memory_order_relaxed))
int caml_mmtk_bar_diag_region = 0;
static uint64_t *caml_mut_gc_barrier_tsc;
static uint64_t *caml_mut_gc_alloc_tsc;
static uint64_t *caml_mut_gc_park_tsc;
static int caml_mut_gc_ndoms;
static uint64_t caml_mut_gc_tsc0;
static double caml_mut_gc_mono0;

static void caml_bar_diag_dump(void)
{
  fprintf(stderr, "[bardiag] region %lu skipped %lu young-slot %lu | satb %lu "
          "idle %lu imm/young %lu young-slot %lu\n",
          BD_GET(caml_mmtk_bd_region),
          BD_GET(caml_mmtk_bd_region_skip),
          BD_GET(caml_mmtk_bd_region_slot),
          BD_GET(bd_satb), BD_GET(bd_satb_idle),
          BD_GET(bd_satb_young), BD_GET(bd_satb_slot));
}

static double caml_mut_gc_now(void)
{
  return (double)caml_time_counter() / 1e9;
}

static void caml_mut_gc_dump(void)
{
  uint64_t barrier = 0, alloc = 0, park = 0;
  double secs = caml_mut_gc_now() - caml_mut_gc_mono0;
  if (caml_mmtk_alloc_jitter)
    fprintf(stderr, "[mmtk] jitter fillers: %llu\n",
            (unsigned long long)atomic_load_explicit(
                &caml_mmtk_jitter_fills, memory_order_relaxed));
  double hz;
  int i;
  for (i = 0; i < caml_mut_gc_ndoms; i++) {
    barrier += caml_mut_gc_barrier_tsc[i];
    alloc   += caml_mut_gc_alloc_tsc[i];
    park    += caml_mut_gc_park_tsc[i];
  }
  hz = secs > 0 ? (double)(MUT_GC_TSC() - caml_mut_gc_tsc0) / secs : 0;
  if (hz <= 0) {
    fprintf(stderr, "[mmtk] mutator GC time: unavailable (no TSC)\n");
    return;
  }
  fprintf(stderr,
          "[mmtk] mutator GC time: %.3f ms (barrier %.3f ms, alloc %.3f ms; "
          "parked %.3f ms excluded)\n",
          (double)(barrier + alloc) / hz * 1e3,
          (double)barrier / hz * 1e3,
          (double)alloc / hz * 1e3,
          (double)park / hz * 1e3);
}
/* ------------------------------------------------------------------------ */

static void caml_mmtk_report_copied(void);
static void caml_mmtk_check_running_init(void);  /* GH issue 24 detector */
static void caml_mmtk_check_note_bound(caml_domain_state *dom);
static void caml_mmtk_check_note_running(uintnat dom, void *pc);
static void caml_mmtk_check_count_stw(void);
static void caml_mmtk_check_note_stopped(uintnat dom, void *pc);
/* Return address of the current function, for detector diagnostics. */
#if defined(__GNUC__) || defined(__clang__)
#define CAML_MMTK_CALLER_PC __builtin_return_address(0)
#else
#define CAML_MMTK_CALLER_PC NULL
#endif
static void caml_mmtk_dump_pause_log(void);  /* #R1 per-pause dump (atexit) */
/* Held from init to atexit; points into the environment, so it stays valid. */
static const char *caml_mmtk_pause_log_path;

void caml_mmtk_init(void)
{
  if (caml_mmtk_initialised) return;

  /* Default to a collecting plan now that MMTk is always on (NoGC can't sustain
     the runtime). The default is **GenImmix**: a copying nursery (CopySpace)
     over an Immix mature space -- the generational, stock-OCaml-faithful plan.
     OCaml allocates a torrent of short-lived data, so a cheap copying nursery
     is the right default (the M8 benchmarking confirmed plain Immix loses on
     allocation-heavy workloads where a nursery collects the young garbage
     cheaply). Caveat: weak-clear timing under generational plans is a known
     tail (see ROADMAP/NOTES); MMTK_WEAK_REFS=0 is the conservative never-clear
     fallback. Override with MMTK_PLAN=<Immix|StickyImmix|ConcurrentImmix|...>.
     */
  const char *plan = getenv("MMTK_PLAN");
  if (plan == NULL || plan[0] == '\0') plan = "GenImmix";

  /* Heap sizing. Default to a DYNAMIC (MemBalancer) heap so the runtime grows
     on demand like stock OCaml -- a CLI tool needs only a few MB of RSS, and
     memory tracks the live set. The old hard-coded fixed 1 GB heap never
     collected until ~1 GB, so allocation-heavy programs used ~15x stock's
     footprint. Pass 0 to mmtk_ocaml_init to request the dynamic default;
     MMTK_HEAP_SIZE_MB=<MB> still pins a fixed heap for benchmarking/repro. */
  /* 0 => dynamic heap (binding chooses min .. physical RAM) */
  size_t heap_bytes = 0;
  const char *heap_env = getenv("MMTK_HEAP_SIZE_MB");
  if (heap_env != NULL && heap_env[0] != '\0') {
    long v = strtol(heap_env, NULL, 10);
    if (v > 0) heap_bytes = (size_t)v * 1024 * 1024;
  }

  mmtk_ocaml_init(heap_bytes, plan);
  caml_mmtk_initialised = 1;
  caml_mmtk_check_running_init();
  caml_mmtk_collects = (strcmp(plan, "NoGC") != 0);
#ifndef _WIN32
  if (pthread_atfork(NULL, NULL, caml_mmtk_atfork_child) != 0)
    caml_fatal_error("MMTk: pthread_atfork failed");
#endif
  /* Bactrian (RQ7) is BOTH: a copying nursery (generational barrier) and a
     concurrently-marked mature space (SATB deletion barrier + continuation
     snapshot/lock machinery). Both flags on arms both halves of
     write_barrier(). */
  caml_mmtk_generational = (strcmp(plan, "GenImmix") == 0
                           || strcmp(plan, "StickyImmix") == 0
                           || strcmp(plan, "GenCopy") == 0
                           || strcmp(plan, "Bactrian") == 0);
  caml_mmtk_concurrent = (strcmp(plan, "ConcurrentImmix") == 0
                          || strcmp(plan, "Bactrian") == 0);
  caml_mmtk_field_log = (strcmp(plan, "LXR") == 0);
  caml_mmtk_cont_resume_hook = caml_mmtk_field_log;

  /* RQ8 (ocaml-mmtk): turn OFF allocation-time zero-fill UNIVERSALLY, for every
     plan including ConcurrentImmix. OCaml fully initializes every block before
     the next GC-observable safepoint, so MMTk eager-zeroing is a redundant
     double-write (~20% of cycles on alloc-heavy code). This is safe for both
     collector families:
     - STW Immix-family plans (GenImmix/Immix/StickyImmix/GenCopy): a collection
       only happens at a safepoint, by which time OCaml has already written
       every field (the unzeroed-minor-heap discipline), so the GC never reads
       garbage.
     - ConcurrentImmix: it is ALLOCATE-BLACK -- newly-allocated objects are born
       marked, and the concurrent marker does NOT field-scan freshly-allocated
     (black) objects, so the header-written / fields-unwritten window is never
             traced. Hence no-zero is safe here too.
     - Bactrian: both arguments compose. Young objects are never traced by the
       concurrent marker (it skips the nursery), nursery collection is STW at a
       safepoint, and mature allocations during marking are born live/black. Set
       before any allocation (this runs at init, before any domain/mutator is
       bound). EXCEPTION: MarkCompact must keep zeroing ON. It is a Lisp-2
       sliding-compaction plan whose mark / compute-forwarding passes
       reconstruct per-object metadata (the per-object VO bit + reserved
       forwarding header word) by reading object fields across the whole heap;
       the unzeroed-minor-heap discipline above does not cover those reads, so
       with no-zero MarkCompact reads garbage and SIGSEGVs on alloc-heavy
       programs (CLBG binarytrees/mandelbrot/knucleotide). It was never
       validated under no-zero (only the Immix family + ConcurrentImmix were).
     */
  mmtk_ocaml_set_alloc_zeroed(strcmp(plan, "MarkCompact") == 0);

  {
    /* On by default; MMTK_WEAK_REFS=0 opts out to the conservative scheme. */
    const char *wr = getenv("MMTK_WEAK_REFS");
    caml_mmtk_weak_refs = (wr == NULL || wr[0] != '0');
  }
  caml_mmtk_poll_debug = (getenv("MMTK_POLL_DEBUG") != NULL);
  {
    const char *cg = getenv("MMTK_CUSTOM_GC_BYTES");
    long v = cg != NULL ? atol(cg) : 0;
    if (v > 0) caml_mmtk_custom_gc_bytes = (size_t)v;
  }

  if (getenv("MMTK_VERBOSE") != NULL) {
    if (heap_bytes == 0)
      fprintf(stderr, "[mmtk] initialised: plan=%s heap=dynamic weak_refs=%d\n",
              plan, caml_mmtk_weak_refs);
    else
      fprintf(stderr, "[mmtk] initialised: plan=%s heap=%zuMiB weak_refs=%d\n",
              plan, heap_bytes / (1024 * 1024), caml_mmtk_weak_refs);
    atexit(caml_mmtk_report_copied);
  }


  {
    /* Shape experiments: large-object placement (see caml_mmtk_semantics). */
    const char *lt = getenv("MMTK_LOS_THRESHOLD");
    if (lt != NULL && lt[0] != '\0') {
      long v = atol(lt);
      if (v > 0) caml_mmtk_los_threshold = (size_t)v;
    }
    {
      /* Value = entropy BITS for the line-granular pad (0..2^bits-1 lines).
         "1" (the historical on-switch) means the default 5 bits = 32 lines;
         2..8 select the range explicitly (6 -> 64 lines, up to 4 KiB pads). */
      if (getenv("MMTK_TEST_MALLOC_MEDIUM") != NULL)
        caml_mmtk_test_malloc_medium = atoi(getenv("MMTK_TEST_MALLOC_MEDIUM"));
      /* Default ON under Bactrian (see caml_mmtk_medium_nonmoving); the env
         var overrides in both directions. */
      if (strcmp(plan, "Bactrian") == 0)
        caml_mmtk_medium_nonmoving = 1;
      if (getenv("MMTK_MEDIUM_NONMOVING") != NULL)
        caml_mmtk_medium_nonmoving = atoi(getenv("MMTK_MEDIUM_NONMOVING"));
      if (getenv("MMTK_TLAB_PREFETCH") != NULL)
        caml_mmtk_tlab_prefetch = atoi(getenv("MMTK_TLAB_PREFETCH"));
      const char *jv = getenv("MMTK_ALLOC_JITTER");
      if (jv != NULL && jv[0] != '\0') {
        int bits = atoi(jv);
        /* Modes (see caml_mmtk_jitter_pad):
             0        disabled
             1        the historical on-switch, same as 5
             2..8     random pad of that many bits of entropy
             16..23   fixed pad of (mode - 16) cache lines
             24, 25   rotating pad over 64 (24) or 16 (25) line positions
           Anything else falls back to 5, with a warning. */
        if (bits == 0) caml_mmtk_alloc_jitter = 0;
        else if (bits == 1) caml_mmtk_alloc_jitter = 5;
        else if ((bits >= 2 && bits <= 8) || (bits >= 16 && bits <= 25))
          caml_mmtk_alloc_jitter = bits;
        else {
          fprintf(stderr, "[mmtk] MMTK_ALLOC_JITTER=%s is not a known mode; "
                  "using 5\n", jv);
          caml_mmtk_alloc_jitter = 5;
        }
      }
    }
  }

  /* D1 mutator-side GC time accounting (see the block comment up top). */
  if (getenv("MMTK_FAST_BARRIER") != NULL && atoi(getenv("MMTK_FAST_BARRIER"))
      && caml_mmtk_concurrent && !caml_mmtk_field_log) {
    uintptr_t info[3];
    if (mmtk_ocaml_barrier_filter_info(info)) {
      caml_mmtk_young_lo = info[0];
      caml_mmtk_young_hi = info[1];
      caml_mmtk_marking_flag = (const _Atomic unsigned char *) info[2];
      /* MMTK_FAST_BARRIER is a bitmask: 1 region old-young skip,
         2 SATB idle skip, 4 SATB immediate/young-old skip, 8 young-slot
         skips (region and SATB). Any non-zero value arms the filter. */
      caml_mmtk_fast_barrier = atoi(getenv("MMTK_FAST_BARRIER"));
      if (getenv("MMTK_BAR_DIAG") != NULL) {
        caml_bar_diag = 1;
        caml_mmtk_bar_diag_region = 1;
        atexit(caml_bar_diag_dump);
      }
    }
  }

  if (getenv("MMTK_MUTATOR_GC_TIME") != NULL) {
    caml_mut_gc_ndoms = caml_params->max_domains;
    caml_mut_gc_barrier_tsc =
      caml_stat_calloc_noexc(caml_mut_gc_ndoms, sizeof(uint64_t));
    caml_mut_gc_alloc_tsc =
      caml_stat_calloc_noexc(caml_mut_gc_ndoms, sizeof(uint64_t));
    caml_mut_gc_park_tsc =
      caml_stat_calloc_noexc(caml_mut_gc_ndoms, sizeof(uint64_t));
    if (caml_mut_gc_barrier_tsc == NULL || caml_mut_gc_alloc_tsc == NULL
        || caml_mut_gc_park_tsc == NULL) {
      fprintf(stderr, "[mmtk] mutator GC time: cannot allocate %d slots, "
              "instrument disabled\n", caml_mut_gc_ndoms);
      caml_mut_gc_ndoms = 0;
    } else
    caml_mut_gc_timing = 1;
    caml_mut_gc_tsc0 = MUT_GC_TSC();
    caml_mut_gc_mono0 = caml_mut_gc_now();
    fprintf(stderr, "[mmtk] mutator GC time: counter = %s\n", MUT_GC_TSC_KIND);
    atexit(caml_mut_gc_dump);
  }

  /* Per-pause STW records (backlog #R1). MMTK_VERBOSE only reports the SUM of
     pause time, which cannot distinguish many small pauses from a few large
     ones - the distinction the GC-shape comparison turns on. Arming here keeps
     the pause path itself free of any I/O: records accumulate in memory and are
     written once at exit. */
  caml_mmtk_pause_log_path = getenv("MMTK_PAUSE_LOG");
  if (caml_mmtk_pause_log_path != NULL
      && strcmp(caml_mmtk_pause_log_path, "1") == 0) {
    /* MMTK_PAUSE_LOG=1: a [mmtk-pause] line per pause on stderr (written by
       the GC worker after the wake-up, outside the measured span) and a
       [mmtk-pause-summary] line at exit. */
    mmtk_ocaml_pause_log_enable_stderr();
    atexit(mmtk_ocaml_pause_log_summary);
  } else if (caml_mmtk_pause_log_path != NULL
             && caml_mmtk_pause_log_path[0] != '\0') {
    mmtk_ocaml_pause_log_enable();
    atexit(caml_mmtk_dump_pause_log);
  }
}

/* Write the per-pause STW records collected during the run. */
static void caml_mmtk_dump_pause_log(void)
{
  int64_t n = mmtk_ocaml_pause_log_dump(caml_mmtk_pause_log_path);
  if (n < 0)
    fprintf(stderr, "[mmtk] pause log: could not write %s\n",
            caml_mmtk_pause_log_path);
  else if (getenv("MMTK_VERBOSE") != NULL)
    fprintf(stderr, "[mmtk] pause log: %lld pauses -> %s\n",
            (long long) n, caml_mmtk_pause_log_path);
}

/* Report how many objects copying collection relocated (Immix defrag, etc.).
   Registered with atexit under MMTK_VERBOSE so we can confirm movement actually
   happened during a run (and exercise the infix-pointer fixup path). */
static void caml_mmtk_report_copied(void)
{
  fprintf(stderr,
          "[mmtk] GCs: %zu (full: %zu), GC time: %llu ms, "
          "objects copied: %zu\n",
          mmtk_ocaml_total_gc_count(),
          mmtk_ocaml_gc_count(),
          (unsigned long long) mmtk_ocaml_gc_time_ms(),
          mmtk_ocaml_objects_copied());
}

/* MMTk is this fork's only garbage collector; it initialises unconditionally at
   the first domain's startup. (NoGC can't sustain the runtime, so the default
   plan is Immix.) */
void caml_mmtk_domain_init(caml_domain_state *dom)
{
  caml_mmtk_init();
  dom->mmtk_mutator = mmtk_ocaml_bind_mutator((uintptr_t)dom);
  if (caml_mmtk_check_running_on) caml_mmtk_check_note_bound(dom);
  /* For collecting plans, spawn the GC worker threads once (must happen before
     an allocation can trigger a collection). */
  if (caml_mmtk_collects && !caml_mmtk_collection_started) {
    mmtk_ocaml_initialize_collection((uintptr_t)dom);
    caml_mmtk_collection_started = 1;
  }

#ifdef NATIVE_CODE
  /* Native code inlines a bump allocator over the young region, so MMTk owns
     the nursery via TLAB nursery-aliasing. This requires the plan's Default
     allocator to be an Immix or a plain bump allocator, which OCaml can
     bump-fill directly:
     - Immix/StickyImmix -- an in-place Immix block (young objects don't move);
     - GenImmix/GenCopy -- the copy-nursery CopySpace bump buffer (a minor GC
       evacuates survivors and hands back a fresh nursery, so young objects
       move);
     - SemiSpace -- the to-space CopySpace bump buffer (whole-heap copy);
     - NoGC -- the never-collected bump space. The C side is allocator-agnostic
       -- caml_mmtk_refill_tlab just receives [start,end) -- and the binding
       (mmtk_ocaml_refill_tlab) picks the right allocator from the plan's
       Default mapping. For a moving plan, young objects move at a collection,
       fixed up via the usual updatable-root scan. MarkSweep (free-list) and
       MarkCompact (its bump allocator reserves a per-object header word and the
       space relies on per-object VO bits, neither of which the inlined fast
       path produces) are NOT supported native -- they abort below. (Bytecode
       allocates through C entry points and is all-MMTk directly, so this is
       native-only.) */
  if (caml_mmtk_refill_tlab_impl(dom, Whsize_wosize(0), 1)) {
    caml_mmtk_tlab = 1;
    if (getenv("MMTK_VERBOSE") != NULL)
      fprintf(stderr, "[mmtk] native nursery: TLAB (MMTk-owned %s block)\n",
              caml_mmtk_generational ? "copy-nursery" : "Immix/bump");
  } else {
    caml_fatal_error(
      "MMTk native code requires a plan whose Default allocator is an Immix or "
      "bump allocator "
      "(Immix/StickyImmix/GenImmix/Bactrian/GenCopy/SemiSpace/NoGC); "
      "MMTK_PLAN=%s has no bump/Immix Default allocator (e.g. MarkSweep's "
      "free-list or MarkCompact's per-object-header bump allocator)",
      getenv("MMTK_PLAN") ? getenv("MMTK_PLAN") : "Immix");
  }
#endif
}


/* Shape experiments (see SHAPE.md, W-tax mechanisms).
   MMTK_LOS_THRESHOLD (bytes) re-routes "large-ish" objects to the LOS instead
   of the nursery bump path. Rationale: bump allocation places big regular
   objects (matmul's 6 KB rows) at a perfectly regular pitch, which at unlucky
   sizes aliases L2 sets (measured: 12.3x LLC-loads at size 768, collapsing to
   2.5x at 800). Vanilla dodges this by placing Max_young_wosize+ objects into
   size-class pools; setting the threshold to 2056 (= Max_young_wosize in
   bytes, +header) mimics that split with one knob.
   MMTK_ALLOC_JITTER=1 instead de-regularizes the pitch in place: before a
   large-ish DEFAULT-semantics allocation, drop a small pseudo-random garbage
   filler block so consecutive big objects stop sharing a stride. The filler is
   unreachable immediately and dies at the next collection; cost is <2% of the
   affected allocation. */
/* Smallest block, in bytes, of the pretenured medium band: the full-block
   size of Max_young_wosize, which is 2056 bytes on 64-bit and 1028 on
   32-bit. */
#define CAML_MMTK_MEDIUM_BYTES \
  ((size_t)Whsize_wosize(Max_young_wosize) * sizeof(value))

Caml_inline int caml_mmtk_semantics(mlsize_t wosize)
{
  size_t bytes = (size_t)(Whsize_wosize(wosize)) * sizeof(value);
  if (bytes >= caml_mmtk_los_threshold) return CAML_MMTK_SEM_LOS;
  if (caml_mmtk_medium_nonmoving && bytes >= CAML_MMTK_MEDIUM_BYTES)
    return CAML_MMTK_SEM_NONMOVING;
  return CAML_MMTK_SEM_DEFAULT;
}
/* Whether a block of [wosize] words from caml_mmtk_alloc_shr is placed outside
   the nursery under a generational plan (the pretenuring band above, or the
   LOS). Pointer fields written into such a block without caml_modify or
   caml_initialize must be handed to caml_mmtk_region_barrier before the next
   collection, or a nursery GC leaves them dangling (see intern.c). */
int caml_mmtk_alloc_shr_is_mature(mlsize_t wosize)
{
  return caml_mmtk_generational
         && caml_mmtk_semantics(wosize) != CAML_MMTK_SEM_DEFAULT;
}

/* xorshift64*; deterministic per process, no clock involved. Every domain
   draws from the one state, so it is advanced with a compare-and-swap. This
   runs only before a >= 2 KiB allocation. */
Caml_inline uint64_t caml_mmtk_jitter_next(void)
{
  uint64_t old = atomic_load_explicit(&caml_mmtk_jitter_state,
                                      memory_order_relaxed);
  uint64_t x;
  do {
    x = old;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
  } while (!atomic_compare_exchange_weak_explicit(
               &caml_mmtk_jitter_state, &old, x,
               memory_order_relaxed, memory_order_relaxed));
  return x * 0x2545F4914F6CDD1Dull;
}

/* Pitch-jitter filler: allocate 1..16 words of immediately-dead Abstract_tag
   garbage ahead of a large-ish bump allocation. Abstract_tag = never scanned,
   so the GC treats it as an opaque dead blob and reclaims it next cycle. */
static void caml_mmtk_jitter_pad(size_t bytes, int sem)
{
  if (caml_mmtk_alloc_jitter && bytes >= 2048
      && (sem == CAML_MMTK_SEM_DEFAULT || sem == CAML_MMTK_SEM_NONMOVING)) {
    /* Entropy in LINES, not words: 8-128 B pads (v1) carry <2 lines of
       set-index entropy - enough to break exact pitch alignment (768) but
       enough to CREATE near-alignments where the natural pitch was benign
       (mm800: LLC-loads 140M -> 217M). 0..31 lines spreads consecutive
       large objects across 32 L2 sets; successive pads accumulate, so
       absolute offsets decorrelate as a random walk. */
    mlsize_t pad;
    if (caml_mmtk_alloc_jitter == 24 || caml_mmtk_alloc_jitter == 25) {
      /* Rotating deterministic pad: step the target cache-set position by one
         line per large allocation (mode 24: 64 positions ~ avg 31.5 lines
         waste; mode 25: 16 positions ~ avg 7.5 lines ~ 8% on 6KB objects).
         Deterministic spread without randomness; robust to the 32KB
         block-alignment phase reset that defeats constant pads (each block's
         interior continues the rotation, so blocks get different phases). */
      static _Atomic unsigned caml_mmtk_rot = 0;
      unsigned mask = caml_mmtk_alloc_jitter == 24 ? 63 : 15;
      unsigned k = atomic_fetch_add_explicit(&caml_mmtk_rot, 1,
                                             memory_order_relaxed) & mask;
      if (k == 0) return;
      pad = 8 * (mlsize_t)k - 1;
    } else if (caml_mmtk_alloc_jitter >= 16) {
      /* Deterministic mode (MMTK_ALLOC_JITTER=16..23): a FIXED pad of L =
         (value-16) cache lines before every >=2KB allocation. A constant
         odd-line total pitch steps the cache set index by an odd amount per
         object - coprime with every power-of-two set count (L1/L2/L3) - so
         column walks over same-sized rows cover sets uniformly, and unlike
         the random mode the pitch stays constant (stride-predictable). */
      int lines = caml_mmtk_alloc_jitter - 16;
      if (lines <= 0) return;
      pad = 8 * (mlsize_t)lines - 1;    /* filler + header = exactly L lines */
    } else {
      pad = 1 + 8 * (mlsize_t)(caml_mmtk_jitter_next()
                               & ((1u << caml_mmtk_alloc_jitter) - 1));
    }
    /* The pad must land in the SAME allocation stream as the object it
       jitters: under medium pretenuring the >=2056B band bumps through the
       mature Immix allocator, and a pad diverted to the nursery would leave
       that stream at exact pitch (and litter the nursery with dead blobs). */
    (void)mmtk_ocaml_alloc(Caml_state->mmtk_mutator, pad, Abstract_tag, sem);
    atomic_fetch_add_explicit(&caml_mmtk_jitter_fills, 1,
                              memory_order_relaxed);
  }
}

/* Note on the header: the binding writes (wosize << 10) | tag, which is the
   correct OCaml header for all non-mixed blocks (the wosize shift is fixed at
   HEADER_TAG_BITS + HEADER_COLOR_BITS = 10, independent of any reserved bits,
   which sit above wosize and stay 0). Mixed blocks (which use reserved bits)
   are not handled yet; NoGC never scans, so this is correct for M1.
   TODO(M2/mixed-blocks): thread `reserved` through the binding's alloc ABI. */

value caml_mmtk_alloc_small(mlsize_t wosize, tag_t tag, reserved_t reserved)
{
  (void)reserved;
  void *p = mmtk_ocaml_alloc(Caml_state->mmtk_mutator, wosize, tag,
                             CAML_MMTK_SEM_DEFAULT);
  /* NULL => heap exhausted after collection. Raise from this C frame (safe to
     longjmp; raising inside MMTk's Rust alloc path would not be). */
  if (p == NULL) caml_raise_out_of_memory();
  /* Minor-words accounting (Gc.minor_words / Gc.counters). The bytecode small
     path allocates straight through MMTk and never touches the young region, so
     caml_gc_minor_words_unboxed's live (young_end - young_ptr) term is always 0
     here -- the only allocation odometer is stat_minor_words. Bump it by this
     block's full size (header + fields). This is the bytecode analogue of the
     native fast path's young_ptr bump (which is accounted at block retirement,
     see caml_mmtk_refill_tlab / caml_mmtk_uninterrupt). One add per object:
     cheap, and bytecode allocation is not a tight native loop. */
  Caml_state->stat_minor_words += Whsize_wosize(wosize);
  return (value)p;
}

value caml_mmtk_alloc_shr(mlsize_t wosize, tag_t tag, reserved_t reserved)
{
  void *p;
  uint64_t t0 = 0, p0 = 0;
  int timed = caml_mut_gc_timing;
  int slot = Caml_state->id;
  int sem = caml_mmtk_semantics(wosize);
  (void)reserved;
  if (caml_mmtk_test_malloc_medium
      && (size_t)(Whsize_wosize(wosize)) * sizeof(value)
         >= CAML_MMTK_MEDIUM_BYTES) {
    header_t *hp = malloc(Bhsize_wosize(wosize));
    if (hp != NULL) {
      *hp = Caml_out_of_heap_header(wosize, tag);
      return Val_hp(hp);
    }
  }
  if (timed) { p0 = caml_mut_gc_park_tsc[slot]; t0 = MUT_GC_TSC(); }
  caml_mmtk_jitter_pad((size_t)Whsize_wosize(wosize) * sizeof(value), sem);
  p = mmtk_ocaml_alloc(Caml_state->mmtk_mutator, wosize, tag, sem);
  if (timed)
    /* Subtract any time spent PARKED for a GC this allocation triggered:
       parked wall is not mutator CPU (see the block comment up top). */
    caml_mut_gc_alloc_tsc[slot] +=
      (MUT_GC_TSC() - t0) - (caml_mut_gc_park_tsc[slot] - p0);
  if (p == NULL) caml_raise_out_of_memory();
  /* Mature-direct pacing tick (pretenure + LOS): batches ~2MB then lets the
     binding evaluate the cycle-trigger law - without this, a workload that
     allocates straight to mature runs to the space-full edge before any
     cycle fires (fragmed; SHAPE round 30). */
  if (sem != CAML_MMTK_SEM_DEFAULT) {
    static _Atomic size_t mature_tick_acc = 0;
    size_t b = (size_t)Whsize_wosize(wosize) * sizeof(value);
    size_t acc = atomic_fetch_add_explicit(&mature_tick_acc, b,
                                           memory_order_relaxed) + b;
    if (acc >= (2u << 20)) {
      /* CAS the counter to zero rather than fetch_sub(acc): two domains
         crossing the threshold together would each subtract their own
         observed total, over-subtracting and wrapping the unsigned counter.
         On CAS failure another domain raced an add in; the bytes stay
         counted and the next crossing ticks. */
      size_t expected = acc;
      if (atomic_compare_exchange_strong_explicit(
              &mature_tick_acc, &expected, 0,
              memory_order_relaxed, memory_order_relaxed))
        mmtk_ocaml_mature_alloc_tick(acc);
    }
  }
  return (value)p;
}

/* Off-heap (custom-block) allocation pressure -> the same pacing tick as
   mature-direct allocation. Stock consumes caml_adjust_gc_speed's accumulator
   in update_major_slice_work; under always-on MMTk that consumer never runs
   (the major slice is inert), so nothing told the GC about memory held
   OUTSIDE the MMTk heap - Bigarrays, GMP limbs, video frames. A frame pool
   holding ~180MB under stock grew to ~25GB of dead off-heap frames here
   because the OCaml-side live set never filled the heap, so no collection
   ever ran the finalizers that release the frames.

   `bytes` is the raw out-of-heap size of the custom block, taken at the
   allocation site in alloc_custom_gen (the stock accumulators clamp per-block
   resources to ~heap/150 before summing, which under-counts large blocks by
   orders of magnitude). Batched ~2MB like the mature-direct tick above, then
   the binding evaluates the same cycle-trigger laws. */
void caml_mmtk_custom_mem_pressure(size_t bytes)
{
  static _Atomic size_t custom_tick_acc = 0;
  size_t b, acc;
  if (!caml_mmtk_collects) return;
  /* Count the bytes as VM-held memory so the ordinary poll path sees them
     (Collection::vm_live_bytes -> reserved pages). The tick below only FLAGS
     the next collection full; with a tiny OCaml-side live set no collection
     would otherwise ever start (measured: 1 GC in a whole frame-pool run). */
  mmtk_ocaml_offheap_credit(bytes);
  b = bytes;
  acc = atomic_fetch_add_explicit(&custom_tick_acc, b,
                                  memory_order_relaxed) + b;
  if (acc >= (2u << 20)) {
    size_t expected = acc;
    if (atomic_compare_exchange_strong_explicit(
            &custom_tick_acc, &expected, 0,
            memory_order_relaxed, memory_order_relaxed)) {
      mmtk_ocaml_mature_alloc_tick(acc);
      /* The tick and the vm_live_bytes credit only make the NEXT collection
         see the pressure - but a program whose OCaml-side allocation is tiny
         (a pool of small records fronting huge off-heap frames) may never
         reach an allocation poll to START one, and on native the poll's TLAB
         early-return makes caml_request_minor_gc() a no-op as well (measured
         both ways: 1 GC across a 6GB frame churn). Start a real collection
         through the binding - non-exhaustive, so it is a nursery GC unless
         the tick's laws above escalated it to full.

         Starter cadence: one collection per nursery-max of off-heap bytes
         (stock's custom-minor law: a minor GC per minor-heap-worth of custom
         mem), NOT per 2MB credit batch - at 2MB the probe run was 95%% GC
         time while still pooling 3x stock's RSS. MMTK_CUSTOM_GC_BYTES
         overrides. Guarded: unmarshalling allocates customs with collection
         disabled; the credit keeps accumulating and the next enabled batch
         collects. */
      {
        static _Atomic size_t starter_acc = 0;
        size_t sacc;
        sacc = atomic_fetch_add_explicit(&starter_acc, acc,
                                         memory_order_relaxed) + acc;
        if (sacc >= caml_mmtk_custom_gc_bytes
            && caml_mmtk_collection_enabled()) {
          size_t sexp = sacc;
          if (atomic_compare_exchange_strong_explicit(
                  &starter_acc, &sexp, 0,
                  memory_order_relaxed, memory_order_relaxed))
            mmtk_ocaml_handle_user_minor_collection_request(
                (uintptr_t) Caml_state);
        }
      }
    }
  }
}

/* Non-raising variant of caml_mmtk_alloc_shr: returns (value)0 on exhaustion
   instead of raising. The unmarshaller uses it so it can run intern_cleanup
   (freeing its state and re-enabling collection) before raising Out_of_memory,
   exactly as the stock caml_shared_try_alloc path does. */
value caml_mmtk_try_alloc_shr(mlsize_t wosize, tag_t tag)
{
  void *p;
  uint64_t t0 = 0, p0 = 0;
  int timed = caml_mut_gc_timing;
  int slot = Caml_state->id;
  int sem = caml_mmtk_semantics(wosize);
  if (timed) { p0 = caml_mut_gc_park_tsc[slot]; t0 = MUT_GC_TSC(); }
  caml_mmtk_jitter_pad((size_t)Whsize_wosize(wosize) * sizeof(value), sem);
  p = mmtk_ocaml_alloc(Caml_state->mmtk_mutator, wosize, tag, sem);
  if (timed)
    caml_mut_gc_alloc_tsc[slot] +=
      (MUT_GC_TSC() - t0) - (caml_mut_gc_park_tsc[slot] - p0);
  return (value)p;
}

/* TLAB refill: hand the domain a fresh MMTk Immix block as its young region,
   in place of a minor GC. `whsize` is the size (in words, header included) the
   triggering allocation needs; the block returned is at least that large.

   Repoints young_start/young_end/young_ptr at the block and (no half-heap major
   trigger, no memprof sampling in this mode) sets both triggers to young_start
   so caml_reset_young_limit makes the fast-path bump the whole block before the
   next refill. Returns 1 on success, 0 on heap exhaustion or if the plan has no
   Immix Default allocator (caller decides whether to raise or fall back). The
   refill may itself trigger an MMTk GC (its block acquisition polls); that is
   safe here because the old young region is exhausted (nothing to lose) and the
   roots are published at this safepoint. */
int caml_mmtk_refill_tlab(caml_domain_state *dom, mlsize_t whsize)
{
  return caml_mmtk_refill_tlab_impl(dom, whsize, 0);
}

/* [at_bind]: the first refill of a domain being created, which holds an MMTk
   binding slot and so must not block for a collection (see
   mmtk_ocaml_refill_tlab_at_bind). */
static int caml_mmtk_refill_tlab_impl(caml_domain_state *dom, mlsize_t whsize,
                                      int at_bind)
{
  uintptr_t start = 0, end = 0;
  int ok;
  uint64_t t0 = 0, p0 = 0;
  int timed = caml_mut_gc_timing;
  int slot = dom->id;
  size_t min_bytes = (size_t)whsize * sizeof(value);
  if (min_bytes == 0) min_bytes = sizeof(value);

  if (timed) { p0 = caml_mut_gc_park_tsc[slot]; t0 = MUT_GC_TSC(); }
  ok = at_bind
    ? mmtk_ocaml_refill_tlab_at_bind(dom->mmtk_mutator, min_bytes, &start, &end)
    : mmtk_ocaml_refill_tlab(dom->mmtk_mutator, min_bytes, &start, &end);
  if (!ok) {
    if (timed)
      caml_mut_gc_alloc_tsc[slot] +=
        (MUT_GC_TSC() - t0) - (caml_mut_gc_park_tsc[slot] - p0);
    return 0;
  }
  if (timed)
    caml_mut_gc_alloc_tsc[slot] +=
      (MUT_GC_TSC() - t0) - (caml_mut_gc_park_tsc[slot] - p0);

  /* Minor-words accounting: the block we are about to replace is retired here.
     The words it consumed (young_end - young_ptr, a downward bump from
     young_end) have been reported live by caml_gc_minor_words_unboxed's
     (young_end - young_ptr) term; fold them into stat_minor_words now, BEFORE
     repointing young_* at the fresh block, so the odometer is preserved across
     the swap. Invariant kept by every retirement point: total_minor_words ==
     stat_minor_words + Wsize_bsize(young_end-young_ptr) The new block starts
     with young_ptr == young_end (consumed 0), so the live term reads 0 and the
     words just moved into stat. Guard the first-ever refill (young_end == NULL
     at domain init): nothing consumed yet. */
  if (dom->young_end != NULL)
    dom->stat_minor_words +=
      Wsize_bsize((char*)dom->young_end - (char*)dom->young_ptr);

  if (caml_mmtk_tlab_prefetch) {
    char *base = (char *)start, *top = (char *)end;
    char *l1_floor = top - 1024 > base ? top - 1024 : base;
    char *a = top - 64;
    for (; a >= l1_floor; a -= 64) CAML_MMTK_PREFETCH_W(a, 3);
    for (; a >= base; a -= 64)     CAML_MMTK_PREFETCH_W(a, 2);
  }

  dom->young_start          = (value*)start;
  dom->young_end            = (value*)end;
  dom->young_ptr            = (value*)end;
  dom->young_trigger        = (value*)start;
  dom->memprof_young_trigger = (value*)start;
  caml_reset_young_limit(dom);
  return 1;
}

/* Report every ephemeron / weak-array field in this domain as a strong root.

   OCaml links weak arrays and ephemerons into per-domain lists
   (domain->ephe_info->{todo,live}); the stock major GC (major_gc.c) is what
   normally marks, updates, and weakly-clears them. We bypass that GC, and these
   blocks are Abstract_tag (so scan_object skips them) and are reachable *only*
   via ephe_info -- so without this, MMTk would treat them as dead, collect/move
   them, and leave dangling pointers in the lists that crash any later ephemeron
   walk (e.g. Gc.full_major). Until proper MMTk weak-reference processing exists
   (ROADMAP workstream E), keep the whole ephemeron graph alive and
   pointer-updated by reporting each block's fields (link, data, keys) and the
   list heads as ordinary roots. This is memory-safe but conservative: weak
   references never clear (the same tradeoff as keeping finalisable values
   alive).

   Called per domain from the binding's root scan
   (scan_roots_in_mutator_thread), alongside caml_do_roots. */
void caml_mmtk_scan_ephe_roots(scanning_action f, void *fdata,
                               caml_domain_state *domain)
{
  struct caml_ephe_info *ei = domain->ephe_info;
  if (ei == NULL) return;

  value *heads[2];
  heads[0] = &ei->todo;
  heads[1] = &ei->live;

  for (int h = 0; h < 2; h++) {
    value *headp = heads[h];
    if (*headp != (value) NULL) f(fdata, *headp, headp);
    for (value e = *headp; e != (value) NULL; e = Ephe_link(e)) {
      /* Pin the ephemeron block so a moving collection can't relocate it: we
         report its interior fields as root slots just below, and those slot
         addresses must stay valid through the collection. (Inert/no-op under
         non-moving plans.) */
      mmtk_ocaml_pin_object((const void *) e);
      mlsize_t wo = Wosize_val(e);  /* fields: 0 link, 1 data, 2.. keys */
      for (mlsize_t i = 0; i < wo; i++) {
        volatile value *slot = Op_val(e) + i;
        f(fdata, *slot, slot);
      }
    }
  }
}

/* -- M6: MMTk-native weak reference / ephemeron processing (experimental)
   ------ Driven by the binding's Scanning::process_weak_refs when
   MMTK_WEAK_REFS=1. Mirrors the stock major GC's two-phase scheme -- ephe_mark
   (major_gc.c) then caml_ephe_clean (weak.c) -- but queries MMTk reachability
   (is_reachable) and relocation (forward) instead of the stock mark bits, and
   resurrects retained data via the MMTk tracer (retain). All callbacks operate
   on whole-object `value`s; the caller (Rust) closes them over the GC worker's
   tracer.

   Object liveness uses the post-strong-closure state: is_reachable(v) is true
   iff the strong transitive closure reached v; forward(v) returns v's current
   address (the new one if a moving plan relocated it, else v); retain(v) traces
   v (keeping it and its closure alive) and returns its current address.
   Interior (infix) pointers are normalised to their block base before querying,
   since MMTk reasons about object starts. The callback typedefs live in
   caml/mmtk.h. */

/* Normalise a possibly-infix pointer to the containing block's base. */
Caml_inline value caml_mmtk_block_base(value v)
{
  if (Is_block(v) && Tag_val(v) == Infix_tag) v -= Infix_offset_val(v);
  return v;
}

/* One marking pass over a single ephemeron list (head at *headp). For each
   reachable ephemeron whose data is non-trivial and not yet retained, retain
   the data iff every block key is reachable. Does NOT clear keys (that is the
   clean pass). Rewrites the list links to forwarded addresses and drops
   unreachable ephemerons from the chain. Returns 1 if any data was newly
   retained. */
static int caml_mmtk_ephe_mark_list(value *headp,
                                    caml_mmtk_ephe_reachable_fn is_reachable,
                                    caml_mmtk_ephe_forward_fn forward,
                                    caml_mmtk_ephe_retain_fn retain, void *ctx)
{
  int progress = 0;
  value *linkp = headp;
  value e = *linkp;
  while (e != (value) NULL) {
    int live = is_reachable(e);
    value cur = live ? forward(e) : e;   /* dead objects don't move */
    value next = Ephe_link(cur);
    if (!live) {
      /* Keep a dead ephemeron LINKED for now -- a finaliser may resurrect this
         block before the clean pass (PR#5233: a finalised weak array).
         Unlinking it here would orphan it from ephe_info so its weak slots
         would never clear after resurrection, leaving dangling pointers. The
         clean pass (which runs after finaliser resurrection) unlinks the ones
         still dead by then. */
      linkp = &Ephe_link(cur);
      e = next;
      continue;
    }
    *linkp = cur;                                      /* fix forwarded link */

    value data = Ephe_data(cur);
    if (data != caml_ephe_none && Is_block(data) && !is_reachable(data)) {
      int all_keys_live = 1;
      mlsize_t size = Wosize_val(cur);
      for (mlsize_t i = CAML_EPHE_FIRST_KEY; i < size; i++) {
        value key = Field(cur, i);
        if (key != caml_ephe_none && Is_block(key)
            && !is_reachable(caml_mmtk_block_base(key))) {
          all_keys_live = 0;
          break;
        }
      }
      if (all_keys_live) {
        Ephe_data(cur) = retain(ctx, data);
        progress = 1;
      }
    }
    linkp = &Ephe_link(cur);
    e = next;
  }
  return progress;
}

/* One clean pass over a single ephemeron list (after the mark fixpoint). For
   each reachable ephemeron: forward surviving block keys; clear (to
   caml_ephe_none) any key whose referent is unreachable, and if any key died,
   clear the data too; otherwise forward the (already-retained) data. Drops
   unreachable ephemerons. */
static void caml_mmtk_ephe_clean_list(value *headp,
                                      caml_mmtk_ephe_reachable_fn is_reachable,
                                      caml_mmtk_ephe_forward_fn forward)
{
  value *linkp = headp;
  value e = *linkp;
  while (e != (value) NULL) {
    int live = is_reachable(e);
    value cur = live ? forward(e) : e;
    value next = Ephe_link(cur);
    if (!live) { *linkp = next; e = next; continue; }
    *linkp = cur;

    int released = 0;
    mlsize_t size = Wosize_val(cur);
    for (mlsize_t i = CAML_EPHE_FIRST_KEY; i < size; i++) {
      value key = Field(cur, i);
      if (key == caml_ephe_none || !Is_block(key)) continue;
      value base = caml_mmtk_block_base(key);
      if (is_reachable(base)) {
        value fwd = forward(base);
        /* keep infix */
        Field(cur, i) = (fwd == base) ? key : fwd + (key - base);
      } else {
        Field(cur, i) = caml_ephe_none;
        released = 1;
      }
    }
    value data = Ephe_data(cur);
    if (data != caml_ephe_none && Is_block(data)) {
      if (released)
        atomic_store_relaxed(Ephe_data_addr(cur), caml_ephe_none);
      else
        atomic_store_relaxed(Ephe_data_addr(cur), forward(data));
    }
    linkp = &Ephe_link(cur);
    e = next;
  }
}

/* Public entry points for the binding. A domain's ephemerons live on two lists
   (todo + live); process both. */
int caml_mmtk_ephe_mark_pass(uintptr_t domain_addr,
                             caml_mmtk_ephe_reachable_fn is_reachable,
                             caml_mmtk_ephe_forward_fn forward,
                             caml_mmtk_ephe_retain_fn retain, void *ctx)
{
  caml_domain_state *domain = (caml_domain_state *) domain_addr;
  struct caml_ephe_info *ei = domain->ephe_info;
  if (ei == NULL) return 0;
  int p = 0;
  p |= caml_mmtk_ephe_mark_list(&ei->todo, is_reachable, forward, retain, ctx);
  p |= caml_mmtk_ephe_mark_list(&ei->live, is_reachable, forward, retain, ctx);
  return p;
}

void caml_mmtk_ephe_clean_pass(uintptr_t domain_addr,
                               caml_mmtk_ephe_reachable_fn is_reachable,
                               caml_mmtk_ephe_forward_fn forward)
{
  caml_domain_state *domain = (caml_domain_state *) domain_addr;
  struct caml_ephe_info *ei = domain->ephe_info;
  if (ei == NULL) return;
  caml_mmtk_ephe_clean_list(&ei->todo, is_reachable, forward);
  caml_mmtk_ephe_clean_list(&ei->live, is_reachable, forward);
}

/* Custom-block finalizers (Custom_operations.finalize). Stock OCaml runs these
   on shared-heap sweep; under MMTk we register each finalizable custom block on
   MMTk's finalizer queue at allocation, and drain the now-dead ones at a
   safepoint. Gated by MMTK_WEAK_REFS (M6); a no-op otherwise, so the default
   keeps today's behaviour (custom finalizers don't run under MMTk). See
   gc/mmtk/NOTES.md. */
void caml_mmtk_register_finalizable(value v)
{
  if (caml_mmtk_weak_refs)
    mmtk_ocaml_add_finalizer((const void *) v);
}

/* True iff [v] is currently the subject of a user Gc.finalise on this domain --
   it sits in the first/last finalisable tables or has already been queued into
   the run queue (todo_head) by caml_mmtk_final_update_first this cycle. Used to
   defer the custom-block finalize a cycle when a user finaliser also targets
   the block (see caml_mmtk_run_custom_finalizers). */
static int caml_mmtk_value_has_user_finaliser(value v)
{
  struct caml_final_info *fi = Caml_state->final_info;
  if (fi == NULL) return 0;
  struct finalisable *sets[2] = { &fi->first, &fi->last };
  for (int s = 0; s < 2; s++) {
    struct finalisable *final = sets[s];
    for (uintnat i = 0; i < final->young; i++)
      if (final->table[i].val == v) return 1;
  }
  for (struct final_todo *todo = fi->todo_head; todo != NULL; todo = todo->next)
    for (int i = 0; i < todo->size; i++)
      if (todo->item[i].val == v) return 1;
  return 0;
}

/* Drain MMTk's ready-to-finalize queue and run each block's finalize op. Called
   at a safepoint from caml_final_do_calls (post-GC, via the action-pending flag
   set in caml_mmtk_uninterrupt). The objects are resurrected/valid for the
   call; after it they are dropped and reclaimed on a later GC.

   GH#11: a custom block that ALSO has a user Gc.finalise (e.g. an in_channel
   with `Gc.finalise close_in`) must NOT have its custom finalize run in the
   SAME cycle the user finaliser runs -- stock OCaml spreads them over two sweep
   cycles. Under MMTk both become ready in one cycle: mmtk-core's Finalization
   (FinalRefClosure) queues the dead block BEFORE process_weak_refs
   (VMRefClosure) resurrects it for the user finaliser. Running both here
   (custom queue first, in caml_final_do_calls) makes caml_finalize_channel
   destroy the channel mutex + free the struct, then the user close_in try_locks
   the freed mutex -> EINVAL -> "try_lock: Invalid argument" abort. So if the
   popped block is also pending in a user finaliser, DEFER it: put it back on
   MMTk's finalizer queue (it was resurrected this cycle, so it is live and
   valid to re-register) and skip running its custom finalize now. The user
   finaliser runs this cycle on the still-valid block (close_in only sets fd=-1;
   it does not free the struct/mutex). A later GC, once the user finaliser has
   dropped the reference, re-queues the now-unreachable block and runs its
   custom finalize cleanly -- mirroring stock's two-cycle separation. */
void caml_mmtk_run_custom_finalizers(void)
{
  if (!caml_mmtk_weak_refs) return;
  uintptr_t p;
  while ((p = mmtk_ocaml_poll_finalizable()) != 0) {
    value v = (value) p;
    if (caml_mmtk_value_has_user_finaliser(v)) {
      /* Defer to a later cycle: re-register (push to candidates, not the ready
         queue, so it is not re-popped this drain) and let the user finaliser
         run first. */
      mmtk_ocaml_add_finalizer((const void *) v);
      continue;
    }
    void (*final_fun)(value) = Custom_ops_val(v)->finalize;
    if (final_fun != NULL) final_fun(v);
  }
}

/* Fill the heap-size fields of Gc.stat from MMTk's accounting (page-granular).
   Under MMTk the stock shared-heap counters are ~0 (the stock heap is
   bypassed), so Gc.stat would otherwise report a near-empty heap. `*live_words`
   is the in-use pages (a proxy for live data, not exact live bytes);
   `*collections` is MMTk's GC count. Words = bytes / sizeof(value). */
void caml_mmtk_gc_stats(uintnat *heap_words, uintnat *live_words,
                        uintnat *free_words, uintnat *collections)
{
  *heap_words  = mmtk_ocaml_total_bytes() / sizeof(value);
  *live_words  = mmtk_ocaml_used_bytes()  / sizeof(value);
  *free_words  = mmtk_ocaml_free_bytes()  / sizeof(value);
  *collections = mmtk_ocaml_gc_count();
}

/* Total bytes reserved by MMTk for the heap. Replaces the stock
   caml_heap_size(shared_heap) query now that the stock shared heap is gone. */
uintnat caml_mmtk_heap_size_bytes(void)
{
  return mmtk_ocaml_total_bytes();
}

/* Service an explicit `Gc` collection request (Gc.major / full_major /
   compact). Under MMTk the stock major-GC machinery (caml_finish_major_cycle)
   must NOT run -- it operates on the bypassed stock shared heap and corrupts
   state (observed: channel/custom-block corruption -> crash under a moving
   plan). Instead trigger a real MMTk collection on the calling domain and block
   until it completes: on return, a stop-the-world pause that stopped this
   domain after the call has finished (on a generational STW plan, a full-heap
   one; see mmtk_ocaml_handle_user_collection_request). No-op for NoGC (cannot
   collect) and in a forked child (GH issue 33, see caml_mmtk_forked_child). */
void caml_mmtk_collect(void)
{
  if (caml_mmtk_collects && !caml_mmtk_in_forked_child())
    mmtk_ocaml_handle_user_collection_request((uintptr_t) Caml_state);
}

/* Forced MINOR collection (non-exhaustive): under the generational plans this
   is a nursery GC -- enough to promote a global-rooted young value out of the
   nursery, without the whole-heap trace caml_mmtk_collect forces. Used by the
   domain-termination result-promotion path (domain.c sync_and_terminate, GH#3):
   the old exhaustive collect there cost ONE FULL STW GC PER Domain TERMINATION,
   the dominant multi-domain scaling pathology on spawn-heavy programs
   (SCALABILITY.md UPDATE 4/5). */
void caml_mmtk_collect_minor(void)
{
  if (caml_mmtk_collects && !caml_mmtk_in_forked_child())
    mmtk_ocaml_handle_user_minor_collection_request((uintptr_t) Caml_state);
}

/* True iff `v` is a heap block currently residing in the generational nursery
   (young space). False for immediates, mature blocks, non-generational plans,
   and NoGC. Used by sync_and_terminate (issue #31) to verify the domain result
   was promoted out of the nursery before it is published to the joiner. */
int caml_mmtk_is_young(value v)
{
  if (!caml_mmtk_collects || !Is_block(v)) return 0;
  return mmtk_ocaml_is_in_nursery((const void *) v) ? 1 : 0;
}

/* LXR (issue #31): durably RC-pin the domain result chain `v` (and its
   transitive children) at domain termination, so it survives this domain's own
   nursery-block sweep/reuse until the joiner reads it via term_sync.state.
   Under LXR the tracing-plan promotion in sync_and_terminate is inert (LXR is
   non-generational: caml_mmtk_is_young always returns 0, so its retry loop is a
   no-op; and the forced caml_mmtk_collect coalesces past the result's
   global-root scan), so without this the result is swept at RC 0 -> SIGSEGV in
   Domain.join. No-op on the tracing/generational plans (they keep the result
   alive via caml_mmtk_collect instead) and when MMTk cannot collect. */
void caml_mmtk_keep_alive(value v)
{
  if (caml_mmtk_collects && Is_block(v))
    mmtk_ocaml_lxr_keep_alive((const void *) v);
}

/* LXR: a continuation has just been resumed (its stack was taken out of it,
   field 0 := NULL, without a write barrier). If the continuation was
   promoted, promotion scanned the suspended stack as the continuation's
   fields and incremented every referent; without matching decrements those
   referents stay counted until a Full (backup-trace) pause. Collect the
   stack's current values (unchanged since the suspension) and hand them to
   the binding, which defers one decrement per referent to the next pause.
   The first, empty call asks whether the continuation is counted at all, so
   an unpromoted continuation costs one call and no stack walk. Called from
   caml_continuation_use_noexc after a successful take (only when
   caml_mmtk_cont_resume_hook is set), so once per resume. Not for
   caml_continuation_borrow, which puts the stack back. Self-gated too: a
   no-op unless the plan is LXR, and in a forked child (no collection can
   run there; GH issue 33). No OCaml allocation. */
#define CAML_MMTK_RESUME_BUF 256
struct caml_mmtk_resume_buf {
  const void *cont;
  size_t n;
  uintptr_t v[CAML_MMTK_RESUME_BUF];
};

static void caml_mmtk_resume_collect(void *data, value v, volatile value *p)
{
  struct caml_mmtk_resume_buf *b = data;
  (void) p;
  if (!Is_block(v)) return;
  b->v[b->n++] = (uintptr_t) v;
  if (b->n == CAML_MMTK_RESUME_BUF) {
    mmtk_ocaml_lxr_continuation_resumed(b->cont, b->v, b->n);
    b->n = 0;
  }
}

void caml_mmtk_cont_resumed(value cont, value stk)
{
  struct caml_mmtk_resume_buf b;
  if (!caml_mmtk_field_log || caml_mmtk_in_forked_child()) return;
  if (Ptr_val(stk) == NULL) return;
  if (!mmtk_ocaml_lxr_continuation_resumed((const void *) cont, b.v, 0))
    return;
  b.cont = (const void *) cont;
  b.n = 0;
  caml_scan_stack(caml_mmtk_resume_collect, 0, &b, Ptr_val(stk), NULL);
  if (b.n > 0) mmtk_ocaml_lxr_continuation_resumed(b.cont, b.v, b.n);
}

/* Generational write barrier. Records that `count` value-sized slots starting
   at `start` may now hold pointers into the nursery, so a young collection
   scans them. Called from caml_modify/write_barrier (count 1, slot-based --
   OCaml hands a field address, not the object), caml_initialize, and array
   blits. Self-gated: a no-op unless an MMTk generational plan is active. */
/* The E1 write-barrier counters (RQ1's mutation-vs-init study) used to live
   here: four plain globals bumped on every caml_modify / caml_initialize /
   barrier call. On multi-domain programs those increments were a cross-domain
   cache-line ping-pong on the hottest write paths (chameneos_redux at 8
   domains: 2.1x wall, 160 -> 68 CPU-seconds once removed). Removed 2026-09-30;
   the study's numbers are in NOTES (2026-06-3x, RQ1). */
void caml_mmtk_region_barrier(volatile value *start, mlsize_t count)
{
  uint64_t t0 = 0;
  int timed = caml_mut_gc_timing;
  if (timed) t0 = MUT_GC_TSC();
  if (caml_mmtk_generational)
    mmtk_ocaml_region_barrier(Caml_state->mmtk_mutator, (uintptr_t) start,
                              (size_t) count);
  if (timed)
    caml_mut_gc_barrier_tsc[Caml_state->id] +=
      MUT_GC_TSC() - t0;
}

/* SATB (snapshot-at-the-beginning) deletion write barrier for the concurrent
   plan (ConcurrentImmix). Greys the OLD referents held in `count` value-sized
   slots at `start` so concurrent marking still reaches an object whose only
   live edge is about to be overwritten. MUST be called BEFORE the store, while
   the slots still hold the old values (the snapshot). Self-gated: a no-op
   unless the concurrent plan is active. Called from write_barrier (caml_modify,
   count 1) and the array-fill paths (before the fill loop). */
void caml_mmtk_satb_barrier(volatile value *start, mlsize_t count)
{
  /* Fires for ConcurrentImmix (SATB delete barrier) AND LXR (field-logging RC
     barrier): both route the pre-store slot to the mutator's installed Barrier
     (SATBBarrier vs FieldBarrier), which dispatches the correct slow path. Only
     called on MUTATIONS (caml_modify / atomic exchange/cas) where the old value
     is valid -- never on caml_initialize, so LXR never logs an initialising
     write as a mutation. */
  uint64_t t0 = 0;
  int timed = caml_mut_gc_timing;
  if (caml_mmtk_fast_barrier) {
    if (caml_bar_diag) BD_INC(bd_satb);
    if ((caml_mmtk_fast_barrier & 2)
        && !atomic_load_explicit(caml_mmtk_marking_flag,
                                 memory_order_relaxed)) {
      if (caml_bar_diag) BD_INC(bd_satb_idle);
      return;
    }
    if ((caml_mmtk_fast_barrier & 4) && count == 1) {
      /* One atomic load: the atomic exchange and CAS paths call this while
         other domains may update the same field. */
      value old = atomic_load_explicit((atomic_value *) start,
                                       memory_order_relaxed);
      if (!Is_block(old) || Is_mmtk_young(old)) {
        if (caml_bar_diag) BD_INC(bd_satb_young);
        return;
      }
    }
    /* A slot inside a young object is post-snapshot: whatever it
       held was stored after marking began, so deleting it loses nothing. */
    if ((caml_mmtk_fast_barrier & 8) && Is_mmtk_young(start)) {
      if (caml_bar_diag) BD_INC(bd_satb_slot);
      return;
    }
  }
  if (timed) t0 = MUT_GC_TSC();
  if (caml_mmtk_concurrent || caml_mmtk_field_log)
    mmtk_ocaml_satb_barrier(Caml_state->mmtk_mutator, (uintptr_t) start,
                            (size_t) count);
  if (timed)
    caml_mut_gc_barrier_tsc[Caml_state->id] +=
      MUT_GC_TSC() - t0;
}

/* Per-continuation scan lock (concurrent plan). Held by a GC worker while it
   scans a continuation's suspended fiber stack; the resume path acquires it
   (blocking) before switching onto that stack, so a resume cannot race the
   concurrent scan. Self-gated: a no-op for every non-concurrent plan (STW
   collectors scan stacks at a safepoint with mutators stopped, so no resume can
   run concurrently). `cont` is the continuation block; we key the lock on its
   address. */
void caml_mmtk_cont_lock(value cont)
{
  if (caml_mmtk_concurrent)
    mmtk_ocaml_cont_lock((uintptr_t) cont);
}

void caml_mmtk_cont_unlock(value cont)
{
  if (caml_mmtk_concurrent)
    mmtk_ocaml_cont_unlock((uintptr_t) cont);
}

/* SATB snapshot of a continuation's suspended fiber stack, taken on the resume
   path BEFORE the resume deletes the cont->stack edge (field 0 -> NULL via a
   raw CAS that bypasses the write barrier). Mirrors vanilla's caml_darken_cont,
   which scans the stack itself when a resume finds it not-yet-marked. Without
   this, a continuation resumed during concurrent marking before any GC worker
   reached it would have its stack roots lost (FinalMark does not re-scan
   mutator roots under this SATB collector). We walk the stack with
   caml_scan_stack and grey each slot's value into the SATB buffer
   (caml_mmtk_satb_barrier), so the marker keeps those snapshot roots live.
   Greying is idempotent, so a double snapshot (worker + resume) is harmless.
   Only meaningful while concurrent marking is in flight; the caller gates on
   mmtk_ocaml_concurrent_marking_active(). */
static void caml_mmtk_satb_grey_stack_slot(void *fdata, value v,
                                           volatile value *slot)
{
  (void)fdata; (void)v;
  caml_mmtk_satb_barrier(slot, 1);
}

void caml_mmtk_cont_snapshot(value cont)
{
  if (!caml_mmtk_concurrent) return;
  if (!mmtk_ocaml_concurrent_marking_active()) return;
  {
    value stk = Field(cont, 0);
    if (Ptr_val(stk) != NULL)
      caml_scan_stack(caml_mmtk_satb_grey_stack_slot, 0, NULL,
                      Ptr_val(stk), NULL);
  }
}

/* -- Stop-the-world ---------------------------------------------------- */

/* Global epoch for the ragged safepoint (caml_mmtk_quiesce_running_domains).
   Bumped (release) by a quiescing writer; each domain stores the current value
   into its own caml_domain_state.mmtk_seen_quiesce_epoch at every safepoint
   (caml_mmtk_quiesce_ack, called from caml_poll_gc_work) with no lock on the
   hot path. The writer waits until every domain RUNNING at call time has acked
   an epoch >= its bump (or left RUNNING), which proves each in-flight lock-free
   reader has passed a safepoint and dropped any pre-bump transient pointer.
   LIVE: caml_mmtk_quiesce_ack is called from caml_poll_gc_work (domain.c). */
static atomic_uintnat caml_mmtk_quiesce_epoch;

/* Max domains the quiesce snapshot buffer holds. Domains are capped by
   caml_params->max_domains (default 128); 256 is a safe ceiling that keeps the
   snapshot on the C stack. mmtk_ocaml_snapshot_running truncates to this. */
#define CAML_MMTK_QUIESCE_MAX_DOMAINS 256
/* Poll interval while waiting for acks (microseconds). Rare op; a short sleep
   avoids busy-spinning a core during the (typically sub-ms) grace period. */
#define CAML_MMTK_QUIESCE_POLL_US 50

/* Hot-path ack: record that this domain has reached a safepoint. Plain atomic
   store, no STW lock. Called from caml_poll_gc_work (both the TLAB and bytecode
   paths) right where the domain self-clears its young_limit poison, so a
   poisoned domain that trapped to the safepoint records its passage in the same
   place it un-poisons. Release-ordered so a reader's prior loads of the (now
   stale) shared state are ordered before the ack the writer observes. No-op
   cost when no quiesce is in flight (a single store of the global epoch). */
void caml_mmtk_quiesce_ack(caml_domain_state *d)
{
  atomic_store_release(&d->mmtk_seen_quiesce_epoch,
                       atomic_load_acquire(&caml_mmtk_quiesce_epoch));
}

/* Cooperatively wait out an in-progress collection: drop the domain lock (which
   removes this domain from MMTk's RUNNING set, so the collector no longer
   awaits it -- exactly what a C blocking section does), mark STOPPED and wait
   for the MMTk resume epoch, then re-acquire the lock. Does NOT re-mark RUNNING
   -- the caller does that via caml_mmtk_become_running (so the RUNNING
   transition and the GC-active check stay atomic w.r.t. the next collection).

   (Under always-on MMTk, stop_all_mutators is the sole all-domains rendezvous.
   OCaml's own STW was retired, so there is no second barrier to deadlock
   against and no backup thread to hand participation to -- releasing the lock
   suffices.) */
static void caml_mmtk_cooperative_park(uintnat domain_state_addr)
{
  if (caml_mmtk_check_running_on) caml_mmtk_check_count_stw();
  caml_release_domain_lock();
  mmtk_ocaml_stw_park(domain_state_addr);   /* mark STOPPED, wait for resume */
  caml_acquire_domain_lock();
}

/* Transition this domain to RUNNING (a must-stop STW participant). If a
   collection is active, mmtk_ocaml_try_mark_running refuses and we park
   cooperatively (above) -- releasing the domain lock so the collector does not
   wait on us -- then retry. We must NOT just spin on "GC active" while holding
   the domain lock: that would keep this domain in the RUNNING set, wedging
   stop_all_mutators on running.is_empty() forever. Used on every
   STOPPED->RUNNING edge: resume from park, leave a blocking section, and a
   child starting OCaml. */
void caml_mmtk_become_running(uintnat domain_state_addr)
{
  if (caml_mmtk_check_running_on) caml_mmtk_check_count_stw();
  while (!mmtk_ocaml_try_mark_running(domain_state_addr)) {
    caml_mmtk_cooperative_park(domain_state_addr);
    if (caml_mmtk_check_running_on) caml_mmtk_check_count_stw();
  }
  if (caml_mmtk_check_running_on)
    caml_mmtk_check_note_running(domain_state_addr, CAML_MMTK_CALLER_PC);
}

/* RUNNING-set detector (GH issue 24; see caml/mmtk.h). The mode is set once
   in caml_mmtk_init, before any second thread or domain exists, and is
   read-only afterwards, from MMTK_CHECK_RUNNING:
     0 = off ("0"; the default outside the debug runtime);
     1 = abort on the first violation (any other value; the debug default);
     2 = "warn": report the first violation per site and kind, count all of
         them, print a summary at exit, and keep running;
     3 = "lost": like 1 but only for kind lost-running; never-running
         violations (a domain that has had no RUNNING edge since it was
         bound) are only counted in the exit summary. */
int caml_mmtk_check_running_on = 0;

/* Race-window widening for tests (MMTK_CHECK_RUNNING_WIDEN_US, detector on
   only): sleep just before a STOPPED mark. Before the GH issue 24 fix the
   mark came after the blocking-section hook had released the domain lock,
   so this widened the GAP-1 window; now the mark is made by the lock holder
   before the release and the sleep only delays the release. */
static long caml_mmtk_check_widen_us = 0;

/* Debug bookkeeping, per domain slot (only touched when the detector is on):
   whether the domain has had a RUNNING edge since it was bound, and who last
   marked it STOPPED (caller's return address, OS thread). Updated without the
   domain lock by design (caml_enter_blocking_section marks STOPPED after the
   hook released it), hence relaxed atomics: this is diagnostic data only. */
#define CAML_MMTK_CHECK_SLOTS 256
static atomic_uintnat caml_mmtk_ever_running[CAML_MMTK_CHECK_SLOTS];
static atomic_uintnat caml_mmtk_last_stop_pc[CAML_MMTK_CHECK_SLOTS];
static atomic_uintnat caml_mmtk_last_stop_thr[CAML_MMTK_CHECK_SLOTS];

/* Warn-mode counters: [site][kind], kind 0 = domain never RUNNING since bind,
   kind 1 = domain was RUNNING before and lost the mark. */
#define CAML_MMTK_CHECK_SITES 8
static _Atomic(const char *) caml_mmtk_check_site[CAML_MMTK_CHECK_SITES];
static atomic_uintnat caml_mmtk_check_count[CAML_MMTK_CHECK_SITES][2];

static uintnat caml_mmtk_thread_self(void)
{
#ifdef _WIN32
  return (uintnat) GetCurrentThreadId();
#else
  return (uintnat) pthread_self();
#endif
}

/* GAP-2 window counter: a thread rewrote its domain's root fields
   (restore_runtime_state) while a collection was active and the domain was
   not RUNNING, i.e. while the pause may be scanning those very fields. */
static atomic_uintnat caml_mmtk_check_restore_in_pause;

void caml_mmtk_check_restore(void)
{
  caml_domain_state *d = Caml_state_opt;
  if (d == NULL || d->mmtk_mutator == NULL) return;
  if (mmtk_ocaml_stw_active() && !mmtk_ocaml_is_running((uintptr_t) d))
    atomic_fetch_add(&caml_mmtk_check_restore_in_pause, 1);
}

/* STW-mutex acquisitions made by RUNNING-set transitions (enter_blocking,
   try_mark_running, park); the detector's own queries are not counted.
   Printed in the warn/lost summary, to measure the cost per blocking
   section of the master-lock hand-off. */
static atomic_uintnat caml_mmtk_check_stw_count;

static void caml_mmtk_check_count_stw(void)
{
  atomic_fetch_add(&caml_mmtk_check_stw_count, 1);
}

static void caml_mmtk_check_running_summary(void)
{
  if (caml_mmtk_check_running_on == 2 && getenv("MMTK_CHECK_RUNNING_STW"))
    fprintf(stderr, "[mmtk] RUNNING-set transitions: STW-mutex "
            "acquisitions=%lu\n",
            (unsigned long) atomic_load(&caml_mmtk_check_stw_count));
  uintnat r = atomic_load(&caml_mmtk_check_restore_in_pause);
  if (r != 0)
    fprintf(stderr,
            "[mmtk] RUNNING-set check: restore_runtime_state during an "
            "active pause while not RUNNING: %lu\n", (unsigned long) r);
  for (int i = 0; i < CAML_MMTK_CHECK_SITES; i++) {
    const char *site = atomic_load(&caml_mmtk_check_site[i]);
    if (site == NULL) continue;
    fprintf(stderr,
            "[mmtk] RUNNING-set violations at %s: never-running=%lu "
            "lost-running=%lu\n", site,
            (unsigned long) atomic_load(&caml_mmtk_check_count[i][0]),
            (unsigned long) atomic_load(&caml_mmtk_check_count[i][1]));
  }
}

static void caml_mmtk_check_running_init(void)
{
  const char *e = getenv("MMTK_CHECK_RUNNING");
  if (e == NULL || e[0] == '\0') {
#ifdef DEBUG
    caml_mmtk_check_running_on = 1;
#else
    caml_mmtk_check_running_on = 0;
#endif
  } else if (strcmp(e, "0") == 0) {
    caml_mmtk_check_running_on = 0;
  } else if (strcmp(e, "warn") == 0) {
    caml_mmtk_check_running_on = 2;
    atexit(caml_mmtk_check_running_summary);
  } else if (strcmp(e, "lost") == 0) {
    caml_mmtk_check_running_on = 3;
    atexit(caml_mmtk_check_running_summary);
  } else {
    caml_mmtk_check_running_on = 1;
  }
  if (caml_mmtk_check_running_on == 1)
    atexit(caml_mmtk_check_running_summary);
  if (caml_mmtk_check_running_on) {
    const char *w = getenv("MMTK_CHECK_RUNNING_WIDEN_US");
    if (w != NULL) caml_mmtk_check_widen_us = strtol(w, NULL, 10);
  }
}

/* The calling thread's own last RUNNING edge (caller of
   caml_mmtk_become_running), cleared when the thread may instead have been
   handed the lock by st_thread_yield (caml_mmtk_check_note_yield). Lets a
   report tell "this thread marked RUNNING itself and the mark was erased
   behind it" (a late STOPPED from another thread) from "this thread got the
   lock through a yield hand-off" (nobody marked RUNNING for it). */
static CAMLthread_local uintnat caml_mmtk_my_edge_pc;

static void caml_mmtk_check_note_running(uintnat dom, void *pc)
{
  int id = ((caml_domain_state *) dom)->id;
  if (id >= 0 && id < CAML_MMTK_CHECK_SLOTS)
    atomic_store_relaxed(&caml_mmtk_ever_running[id], 1);
  caml_mmtk_my_edge_pc = (uintnat) pc;
}

void caml_mmtk_check_note_yield(void)
{
  caml_mmtk_my_edge_pc = 0;
}

static void caml_mmtk_check_note_stopped(uintnat dom, void *pc)
{
  int id = ((caml_domain_state *) dom)->id;
  if (id >= 0 && id < CAML_MMTK_CHECK_SLOTS) {
    atomic_store_relaxed(&caml_mmtk_last_stop_pc[id], (uintnat) pc);
    atomic_store_relaxed(&caml_mmtk_last_stop_thr[id],
                         caml_mmtk_thread_self());
  }
}

/* A domain slot was (re)bound: forget the previous occupant's history. */
static void caml_mmtk_check_note_bound(caml_domain_state *dom)
{
  if (dom->id >= 0 && dom->id < CAML_MMTK_CHECK_SLOTS) {
    atomic_store_relaxed(&caml_mmtk_ever_running[dom->id], 0);
    atomic_store_relaxed(&caml_mmtk_last_stop_pc[dom->id], 0);
    atomic_store_relaxed(&caml_mmtk_last_stop_thr[dom->id], 0);
  }
}

/* The slow path of Caml_mmtk_check_running. Called by a thread that holds
   its domain lock and is about to run OCaml code.

   Guards (the windows in which a lock holder is legitimately absent from the
   RUNNING set, all excluded here):
   - no domain bound (Caml_state_opt == NULL) or its mutator not yet
     registered (mmtk_mutator == NULL): boot and the spawn window before
     caml_mmtk_domain_init;
   - the domain has left the runtime's STW participant set on its terminate
     path (caml_domain_is_stw_participant() == 0): domain.c marks it
     STOPPED just before that, and it runs no OCaml afterwards;
   - parking: the check sites are after caml_mmtk_become_running /
     caml_mmtk_stw_poll return, never inside a park, so a parked domain is
     never checked.
   A domain that was bound but has had no RUNNING edge yet is NOT excused:
   it is reported with kind "never-running".

   Lock order: the caller holds its domain lock (and, under systhreads, owns
   the master lock, i.e. m->busy, but not m->lock). mmtk_ocaml_is_running
   takes only the binding's STW mutex, a leaf lock: nothing is acquired while
   it is held, and stop_all_mutators drops it before poisoning domains. This
   is the same domain-lock -> STW-mutex order that caml_mmtk_become_running
   (mmtk_ocaml_try_mark_running) already uses, so the check adds no new lock
   edge. It never waits on gc_active and does not touch the RUNNING set, so it
   cannot change the protocol; the extra STW-mutex acquisition may perturb
   timing. */
void caml_mmtk_check_running(const char *where, const char *file, int line)
{
  caml_domain_state *d = Caml_state_opt;
  int id, kind, first = 1;
  uintnat stop_pc = 0, stop_thr = 0;
  if (d == NULL || d->mmtk_mutator == NULL) return;
  if (!caml_domain_is_stw_participant()) return;
  if (mmtk_ocaml_is_running((uintptr_t) d)) return;
  id = d->id;
  kind = 1;
  if (id >= 0 && id < CAML_MMTK_CHECK_SLOTS) {
    kind = atomic_load_relaxed(&caml_mmtk_ever_running[id]) ? 1 : 0;
    stop_pc = atomic_load_relaxed(&caml_mmtk_last_stop_pc[id]);
    stop_thr = atomic_load_relaxed(&caml_mmtk_last_stop_thr[id]);
  }
  {
    int i;
    for (i = 0; i < CAML_MMTK_CHECK_SITES; i++) {
      const char *expected = NULL;
      if (atomic_compare_exchange_strong(&caml_mmtk_check_site[i],
                                         &expected, where)
          || expected == where)
        break;
    }
    if (i < CAML_MMTK_CHECK_SITES)
      first = atomic_fetch_add(&caml_mmtk_check_count[i][kind], 1) == 0;
  }
  /* warn: report the first per site and kind; lost: count never-running
     silently (a separate, boot-time gap) and act on lost-running only. */
  if (caml_mmtk_check_running_on == 2 && !first) return;
  if (caml_mmtk_check_running_on == 3 && kind == 0) return;
  fprintf(stderr,
          "[mmtk] RUNNING-set violation (GH issue 24) at %s (%s:%d): "
          "domain %d holds its lock and runs OCaml but is not RUNNING; "
          "kind=%s gc_active=%d thread=0x%lx last-stop-by thread=0x%lx "
          "pc=%p own-last-running-edge pc=%p\n",
          where, file, line, id,
          kind ? "lost-running" : "never-running",
          (int) mmtk_ocaml_stw_active(),
          (unsigned long) caml_mmtk_thread_self(),
          (unsigned long) stop_thr, (void *) stop_pc,
          (void *) caml_mmtk_my_edge_pc);
#if defined(__APPLE__) || defined(__GLIBC__)
  {
    void *pcs[64];
    int n = backtrace(pcs, 64);
    backtrace_symbols_fd(pcs, n, 2);
    if (stop_pc != 0) {
      void *p = (void *) stop_pc;
      fprintf(stderr, "[mmtk]   last STOPPED mark came from: ");
      fflush(stderr);
      backtrace_symbols_fd(&p, 1, 2);
    }
    if (caml_mmtk_my_edge_pc != 0) {
      void *p = (void *) caml_mmtk_my_edge_pc;
      fprintf(stderr, "[mmtk]   own last RUNNING edge came from: ");
      fflush(stderr);
      backtrace_symbols_fd(&p, 1, 2);
    }
  }
#endif
  fflush(stderr);
  if (caml_mmtk_check_running_on != 2) abort();
}

/* Park the calling domain for an in-progress MMTk collection, then resume as a
   RUNNING participant. Called from block_for_gc (the triggering domain) and the
   safepoint poll. */
void caml_mmtk_park(uintnat domain_state_addr)
{
  uint64_t t0 = 0;
  int timed = caml_mut_gc_timing;
  int slot = ((caml_domain_state *)domain_state_addr)->id;
  if (timed) t0 = MUT_GC_TSC();
  caml_mmtk_cooperative_park(domain_state_addr);
  caml_mmtk_become_running(domain_state_addr);
  if (timed) caml_mut_gc_park_tsc[slot] += MUT_GC_TSC() - t0;
}

/* Called from caml_handle_gc_interrupt at every safepoint. If MMTk has a
   collection in progress, park this domain (roots are already published by the
   safepoint, e.g. Setup_for_event) until the collection finishes. */
void caml_mmtk_stw_poll(void)
{
  if (mmtk_ocaml_stw_active()) {
    caml_mmtk_park((uintnat) Caml_state);
  }
}

/* Poison a domain's young_limit so its next safepoint check
   (Caml_check_gc_interrupt) traps into caml_handle_gc_interrupt. */
void caml_mmtk_interrupt(uintnat domain_state_addr)
{
  caml_domain_state *d = (caml_domain_state *) domain_state_addr;
  atomic_store_release(&d->young_limit, (uintnat) CAML_UINTNAT_MAX);
}

/* Reset a domain's young_limit (un-poison) after the collection.

   In TLAB mode, also discard the domain's young region so it refills a fresh
   MMTk block on its next allocation. This is essential for correctness: a GC
   may have relocated (moving plans) or reclaimed lines around the objects the
   domain already placed in its current block, so the unused tail [young_start,
   young_ptr) and the block pointers themselves can no longer be trusted. The
   live objects already allocated survived via root tracing (and had their
   references fixed up if moved); we simply stop bumping into the stale block.
   Setting young_ptr = young_start makes the next fast-path allocation trap to
   caml_alloc_small_dispatch, which refills. Safe to do from the GC worker here:
   all mutators are stopped. */
void caml_mmtk_uninterrupt(uintnat domain_state_addr)
{
  caml_domain_state *d = (caml_domain_state *) domain_state_addr;
  if (caml_mmtk_tlab) {
    /* Minor-words accounting: a collection discards this domain's current block
       (the unused tail and the block pointers can no longer be trusted -- see
       below). The words it consumed (young_end - young_ptr) were reported live
       by caml_gc_minor_words_unboxed; fold them into stat_minor_words now so
       the odometer survives the discard.

       Double-count hazard: the discard below sets young_ptr = young_start so
       the next allocation traps and refills. If we left young_end pointing at
       the old block, the live term Wsize_bsize(young_end - young_ptr) would
       then read the WHOLE block (young_end - young_start) -- re-adding the
       consumed words AND counting the never-allocated tail. We therefore also
       collapse the live range by setting young_end = young_start, so the live
       term reads 0 and the invariant total == stat +
       Wsize_bsize(young_end-young_ptr) still holds. The block is fully
       discarded (young_start == young_end == young_ptr); the next fast-path
       alloc traps to caml_alloc_small_dispatch and refills. */
    d->stat_minor_words +=
      Wsize_bsize((char*)d->young_end - (char*)d->young_ptr);
    d->young_end             = d->young_start;
    d->young_ptr             = d->young_start;
    d->young_trigger         = d->young_start;
    d->memprof_young_trigger = d->young_start;
    /* Leave the young region COLLAPSED (young_start == young_end == young_ptr);
       the mutator refills its own TLAB at its next allocation
       (caml_alloc_small_dispatch, a normal mutator safepoint, outside any GC
       lock). We must NOT drive the allocator here. This runs inside
       resume_mutators (binding/src/collection.rs), which MMTk calls from
       on_gc_finished while holding the WorkerMonitorSync lock.
       caml_mmtk_refill_tlab can hit a full space -> Space::acquire ->
       GCTrigger::poll -> request_schedule_collection ->
       WorkerMonitor::make_request, which re-takes that same lock -> a GC worker
       self-deadlocks on a lock it already holds (rr/core-confirmed via the
       deterministic ocamldoc man-gen hang; gc/mmtk/NOTES.md). The sibling MMTk
       bindings (mmtk-openjdk/julia/ruby) all resume WITHOUT touching the
       allocator, for exactly this reason -- resume_mutators only unblocks
       mutators. (The fft poll-trap micro-perf an eager refill once avoided -- a
       collapsed region keeps young_ptr at young_limit so an alloc-light hot
       loop traps at every poll -- must be re-homed to the mutator's OWN resume
       path, caml_mmtk_become_running, not this GC-worker hook. TODO; see
       ROADMAP.) caml_reset_young_limit below is still valid for the collapsed
       region. */
  }
  /* A GC just finished -- MMTk's finalizer queue may now hold dead custom
     blocks. Flag pending actions so this domain drains + runs them
     (caml_final_do_calls -> caml_mmtk_run_custom_finalizers) at its next
     safepoint. */
  if (caml_mmtk_weak_refs) caml_set_action_pending(d);
  caml_reset_young_limit(d);
}

/* Ragged safepoint (excise Phase 2, step 1): block the caller until every OCaml
   domain that was RUNNING OCaml at call time has passed one safepoint OR left
   the RUNNING set (parked / blocked / terminated). No global STW barrier, no
   GC. The two future callers (frametables RCU retire; runtime_events ring
   teardown) publish new state, then call this to drain all in-flight lock-free
   readers of the OLD state before freeing it. LIVE: the runtime_events ring
   teardown (runtime_events.c) is the current caller.

   Protocol:
   1. epoch = ++caml_mmtk_quiesce_epoch (release). Domains store this into their
      own mmtk_seen_quiesce_epoch at each safepoint (caml_mmtk_quiesce_ack).
   2. The caller is itself RUNNING and holds its domain lock; if it spun here it
      could deadlock a concurrent GC (which waits for running.is_empty()). So it
      leaves RUNNING for the wait -- caml_mmtk_enter_blocking(self) -- and
      re-enters cooperatively afterwards (caml_mmtk_become_running(self)), the
      exact handoff a C blocking section uses. As the WRITER it reads nothing of
      the old state between publish and free, so dropping RUNNING is
      reader-safe.
   3. Snapshot the RUNNING set NOW (mmtk_ocaml_snapshot_running). Domains in it
      are the in-flight readers we must wait for. (A domain that re-enters
      RUNNING after the bump via try_mark_running was STOPPED during our
      publish, so it cannot hold a pre-bump pointer -- and it is NOT in our
      snapshot, so it never makes us hang.)
   4. Poison every snapshot domain (caml_mmtk_interrupt) so a running one traps
      to its next safepoint and acks. A domain self-clears its OWN young_limit
      at that safepoint (caml_reset_young_limit), so we never call
      caml_mmtk_uninterrupt -- which would clobber a CONCURRENT GC's poison.
   5. Wait until, for every snapshot domain, EITHER mmtk_seen_quiesce_epoch >=
      epoch (it acked) OR it is no longer RUNNING (mmtk_ocaml_is_running == 0:
      parked / blocked / terminated holds no transient reader pointer). Poll on
      a short sleep, re-poisoning stragglers each round (a domain may have
      cleared its poison at an unrelated safepoint before acking our epoch).

   Latency caveat: a domain spinning in a tight allocation-free, poll-free loop
   never reaches a safepoint; the young_limit poison only bites at the next
   allocation or explicit poll. OCaml's bytecode loop polls and native
   back-edges insert poll points, so ordinary code reaches a safepoint promptly,
   but a hand-rolled C busy-loop with no caml_process_pending_actions is a
   (pre-existing, same as GC STW) bounded-latency exception.

   Re-entrancy: the epoch is a single global monotone counter, so two concurrent
   quiescers are individually correct (each waits for acks >= its OWN bump, and
   a later bump only makes earlier waiters' predicate easier). The future
   callers still serialise themselves with their own retire/teardown lock; this
   primitive does not require it for safety. */
void caml_mmtk_quiesce_running_domains(void)
{
  uintnat self = (uintnat) Caml_state;
  uintnat epoch = atomic_fetch_add(&caml_mmtk_quiesce_epoch, 1) + 1;

  /* Leave RUNNING for the wait so a concurrent GC's running.is_empty() barrier
     does not wait on us (we hold our domain lock and are RUNNING). The backup
     thread covers our OCaml-STW participation while we are stopped. */
  caml_mmtk_enter_blocking(self);

  /* Snapshot the domains RUNNING right now -- the in-flight readers to drain.
     Self was just removed from RUNNING by enter_blocking, so it is not awaited.
     */
  uintnat snap[CAML_MMTK_QUIESCE_MAX_DOMAINS];
  size_t n = mmtk_ocaml_snapshot_running(snap, CAML_MMTK_QUIESCE_MAX_DOMAINS);

  for (;;) {
    int all_done = 1;
    for (size_t i = 0; i < n; i++) {
      caml_domain_state *d = (caml_domain_state *) snap[i];
      if (atomic_load_acquire(&d->mmtk_seen_quiesce_epoch) >= epoch)
        continue;               /* acked a safepoint at/after our bump */
      if (!mmtk_ocaml_is_running(snap[i]))
        continue;             /* parked/blocked/gone: holds no reader */
      /* Still RUNNING and not yet acked -- poison so it traps to a safepoint.
         */
      caml_mmtk_interrupt(snap[i]);
      all_done = 0;
    }
    if (all_done) break;
    caml_mmtk_sleep_us(CAML_MMTK_QUIESCE_POLL_US);
  }

  /* Re-enter OCaml as a RUNNING participant (parks cooperatively if a GC is now
     active). We do NOT un-poison anyone: each target self-cleared its own
     young_limit at its safepoint, and a global uninterrupt would clobber a
     concurrent GC's poison. */
  caml_mmtk_become_running(self);
}

/* A domain is entering / leaving a C blocking section. While blocking it is
   safe for GC; on leaving it must wait out any in-progress collection.

   Callers hold the domain lock and pass their caml_domain_state address:
   the default blocking-section hooks (runtime/signals.c) call enter just
   before releasing the lock and leave just after re-acquiring it, and the
   systhreads master lock does the same on a release with no waiting thread
   and on the next acquire (GH issue 24: only the lock holder may change the
   domain's RUNNING state, or a late STOPPED mark can erase the RUNNING mark
   of the thread that took the lock next). `dom == 0` (no domain bound) is
   a no-op, and the `mmtk_mutator != NULL` guard keeps enter/leave balanced
   across binding and after a domain has been deregistered. */
void caml_mmtk_enter_blocking(uintnat dom)
{
  if (dom != 0 && ((caml_domain_state *) dom)->mmtk_mutator != NULL) {
    if (caml_mmtk_check_running_on && caml_mmtk_check_widen_us > 0)
      caml_mmtk_sleep_us((unsigned) caml_mmtk_check_widen_us);
    mmtk_ocaml_enter_blocking(dom);
    if (caml_mmtk_check_running_on) {
      caml_mmtk_check_count_stw();
      caml_mmtk_check_note_stopped(dom, CAML_MMTK_CALLER_PC);
    }
  }
}

void caml_mmtk_leave_blocking(uintnat dom)
{
  if (dom != 0 && ((caml_domain_state *) dom)->mmtk_mutator != NULL)
    caml_mmtk_become_running(dom);
}

/* Binding slots for domain creation (see caml/mmtk.h and domain_create). */
int caml_mmtk_try_begin_bind(void)
{
  return mmtk_ocaml_try_begin_bind();
}

void caml_mmtk_end_bind(void)
{
  mmtk_ocaml_end_bind();
}

/* Called when a domain terminates: deregister it so collections no longer wait
   for it or scan it.

   No park is needed. By the time caml_domain_terminate calls us, the domain has
   left the runtime's STW participant set (stop_active_domain) and is no longer
   executing OCaml, so it is absent from MMTk's RUNNING set -- a collection in
   flight does not wait for it. Deregistering removes it from both the mutator
   registry and the RUNNING set (active_plan::deregister_by_addr). This subsumes
   the former terminate-specific park special-case (the terminating domain no
   longer needs to park at all). The caller still holds domain_lock continuously
   across teardown to keep the slot from being reused mid-teardown -- unchanged
   and orthogonal to MMTk. */
void caml_mmtk_domain_terminate(caml_domain_state *dom)
{
  if (dom->mmtk_mutator == NULL) return;
  /* Deregister first: this removes the domain from BOTH the mutator registry
     (so a collection started from now on will not scan it) AND the RUNNING set
     (so an in-progress stop_all_mutators that is waiting for all running
     domains to stop no longer waits for this one -- it has left OCaml STW too
     and sits in C teardown with no safepoint, exactly the un-stoppable case bug
     #3b is about).

     Deregistration also flushes the mutator's barrier buffers (remembered
     sets), and that must not overlap a pause. The domain is STOPPED but still
     registered here, so a pause that froze the mutator set before this point
     has a ScanMutatorRoots packet for it, and that packet flushes the same
     buffers on a GC worker. Two unsynchronised flushes can both take the same
     buffer; each wraps it in a work packet, and dropping the second packet
     frees it again (GH issue 39: "double free or corruption" / "pointer being
     freed was not allocated" in a GC worker dropping a work packet). Hold a
     binding slot across the deregistration: it is granted only while no
     collection is active, and stop_all_mutators waits for held slots before
     it freezes the mutator set, so no pause flushes this mutator
     concurrently, and the next pause no longer sees it. */
  while (!caml_mmtk_try_begin_bind())
    mmtk_ocaml_wait_collection_done();
  mmtk_ocaml_deregister_domain((uintptr_t) dom);
  caml_mmtk_end_bind();
  /* Then, if a collection is in progress, wait for it to finish before
     returning to caml_domain_terminate, which tears this domain's stack/roots
     down. A collection that snapshotted the registry just BEFORE the deregister
     above still holds this domain's mutator pointer and is scanning its roots;
     tearing them down concurrently traced a freed/garbage slot -> the MMTk
     "cannot trace object" panic (bug #3) seen in the spawn-burn tests. Waiting
     keeps the roots valid until that scan completes. We do NOT release
     domain_lock here: the domain has already left OCaml's STW participant set
     (stop_active_domain), so OCaml STW will not wait for us and cannot
     deadlock, while domain_lock must stay held across teardown to keep the slot
     from being reused mid-teardown (domain_create blocks on the same lock). */
  mmtk_ocaml_wait_collection_done();
  dom->mmtk_mutator = NULL;
}

/* Deregister a domain WITHOUT waiting for an in-flight collection -- used by
   caml_stop_all_domains (excise Phase 3b) when the main domain forcibly cancels
   running peers at process exit. Unlike caml_mmtk_domain_terminate, the caller
   does NOT tear the peer's stack/roots down (it was pthread_cancel'd in an
   unknown state and left in memory), so there is nothing to protect with a
   collection-done wait; we only need to remove the dead peer from MMTk's
   mutator registry + RUNNING set so a stop_all_mutators stops awaiting a thread
   that will never reach a safepoint again. Idempotent / no-op if not bound. */
void caml_mmtk_deregister_domain(caml_domain_state *dom)
{
  if (dom->mmtk_mutator == NULL) return;
  mmtk_ocaml_deregister_domain((uintptr_t) dom);
  dom->mmtk_mutator = NULL;
}

/* Wait out the grace period of any in-flight collection (returns at once if
   none is active). C wrapper so the OCaml runtime can RCU-retire memory that a
   GC worker may have snapshotted as a root before freeing it.
   caml_mmtk_domain_terminate above uses the same primitive to keep a
   terminating domain's OWN roots valid until the scanning collection completes;
   free_domain_ml_values in domain.c uses this wrapper to give the per-spawn
   domain_ml_values global-root block the same guarantee (GH#15 Bug B: a
   collection started AFTER caml_domain_terminate's wait may still hold
   &ml_values->callback/&term_sync -- freeing the block underneath it traced a
   dangling slot -> "cannot trace object" panic). */
void caml_mmtk_wait_collection_done(void)
{
  mmtk_ocaml_wait_collection_done();
}
