//! C-exported API for the OCaml 5.x MMTk binding.
//!
//! `tls` for a mutator is the address of the domain's `caml_domain_state`
//! struct.  All exported symbols use the `mmtk_ocaml_*` prefix.

use std::ffi::CStr;
use std::sync::atomic::{AtomicBool, Ordering};

use mmtk::memory_manager;
use mmtk::util::alloc::{
    AllocationOptions, Allocator, AllocatorSelector, BumpAllocator, ImmixAllocator,
};
use mmtk::util::opaque_pointer::{OpaquePointer, VMMutatorThread, VMThread};
use mmtk::util::{Address, ObjectReference};
use mmtk::AllocationSemantics;
use mmtk::MMTKBuilder;

use mmtk_ocaml_common::header::{make_header, WORD_SIZE};
use mmtk_ocaml_common::object_model::OBJECT_REF_OFFSET;
use mmtk_ocaml_common::slot::OCamlMemorySlice;

use crate::active_plan::{deregister_by_ptr, register_mutator};
use crate::{mmtk, OCamlVM, SINGLETON};

/// Best-effort physical RAM size in bytes — the upper bound for the default dynamic
/// heap. Returns 0 if it can't be determined (caller falls back to a large constant).
fn physical_memory_bytes() -> usize {
    #[cfg(target_os = "linux")]
    {
        let pages = unsafe { libc::sysconf(libc::_SC_PHYS_PAGES) };
        let page_size = unsafe { libc::sysconf(libc::_SC_PAGESIZE) };
        if pages > 0 && page_size > 0 {
            return (pages as usize).saturating_mul(page_size as usize);
        }
        0
    }
    #[cfg(target_os = "macos")]
    {
        let mut mem: u64 = 0;
        let mut size = core::mem::size_of::<u64>();
        let mut mib = [libc::CTL_HW, libc::HW_MEMSIZE];
        let rc = unsafe {
            libc::sysctl(
                mib.as_mut_ptr(),
                mib.len() as libc::c_uint,
                &mut mem as *mut u64 as *mut libc::c_void,
                &mut size,
                core::ptr::null_mut(),
                0,
            )
        };
        if rc == 0 {
            mem as usize
        } else {
            0
        }
    }
    #[cfg(not(any(target_os = "linux", target_os = "macos")))]
    {
        0
    }
}

// ── Init ──────────────────────────────────────────────────────────────────

/// Initialise MMTk.  Call once (from `caml_main`/startup) before any domain
/// is bound. `plan` is a GC plan name: "NoGC", "MarkSweep", "Immix", …
#[no_mangle]
pub extern "C" fn mmtk_ocaml_init(heap_size: usize, plan: *const libc::c_char) {
    // GH#15 Bug B safeguard. A panic anywhere in MMTk/GC code is unrecoverable.
    // Rust's default is to unwind only the *panicking thread*, so when a GC worker
    // panics (e.g. trace_object mis-tracing a terminating domain's root -> "cannot
    // trace object") that worker thread dies silently while WorkerMonitor.worker_count
    // still counts it; on_last_parked then never reaches parked==worker_count, so the
    // collection never finishes, gc_active stays true, and every mutator deadlocks in
    // wait_collection_done -- a silent hang. Install a process-wide panic hook that
    // prints the panic (via the chained default hook) then ABORTs, turning that hang
    // into a loud SIGABRT + core. Installed once, before any GC worker is spawned.
    {
        use std::sync::Once;
        static HOOK: Once = Once::new();
        HOOK.call_once(|| {
            let default_hook = std::panic::take_hook();
            std::panic::set_hook(Box::new(move |info| {
                default_hook(info);
                eprintln!(
                    "[mmtk-ocaml] FATAL: panic in MMTk/GC code is unrecoverable; \
                     aborting the process (GH#15 Bug B safeguard)."
                );
                std::process::abort();
            }));
        });
    }

    let plan_str = unsafe { CStr::from_ptr(plan).to_str().expect("invalid plan string") };

    // Trusted-field-load fast path (slot.rs): enable for stop-the-world plans, whose
    // object scans never run concurrently with mutator heap writes, so a heap field
    // classified during scanning cannot change before the worker loads it. The
    // concurrent plans (ConcurrentImmix/Bactrian/LXR) scan while mutators run, so
    // they must keep revalidating every load — leave it off (default) for them.
    // MMTK_NO_TRUSTED_LOADS=1 forces the fast path off (A/B / bisection knob).
    let trusted_allowed = std::env::var_os("MMTK_NO_TRUSTED_LOADS").is_none();
    let concurrent_plan = matches!(plan_str, "ConcurrentImmix" | "Bactrian" | "LXR");
    let stw_trusted = !concurrent_plan && trusted_allowed;
    mmtk_ocaml_common::slot::set_stw_trusted(stw_trusted);
    // Skip immediate fields at scan time (common/src/scanning.rs
    // SKIP_IMMEDIATE_SLOTS): every plan except LXR, whose RC trace must visit
    // every field of a promoted object to unlog it. MMTK_NO_SKIP_IMMEDIATES=1
    // restores enqueue-everything (A/B knob).
    let skip_imm = plan_str != "LXR" && std::env::var_os("MMTK_NO_SKIP_IMMEDIATES").is_none();
    mmtk_ocaml_common::scanning::set_skip_immediate_slots(skip_imm);
    // Copy counting is telemetry: arm it only when someone will read it. Not
    // under MMTK_PAUSE_LOG: nothing there reads the count, and its locked
    // per-copy add would inflate the very pauses being measured.
    if std::env::var_os("MMTK_VERBOSE").is_some() {
        mmtk_ocaml_common::object_model::COUNT_COPIES
            .store(true, std::sync::atomic::Ordering::Relaxed);
    }
    // Concurrent plans: trust dynamically — inside STW pauses only (the S1 fast
    // path toggles on at stop_all_mutators, off at resume_mutators).
    if concurrent_plan && trusted_allowed {
        crate::collection::DYNAMIC_TRUSTED.store(true, std::sync::atomic::Ordering::Relaxed);
    }


    let mut builder = MMTKBuilder::new();
    assert!(
        memory_manager::process(&mut builder, "plan", plan_str),
        "unknown MMTk plan: {}", plan_str
    );
    // Transparent hugepages ON by default on Linux (madvise). mmtk-core accepts
    // `transparent_hugepages=true` only on Linux (its option validator rejects it
    // elsewhere, and the macOS CI runner died on this assert), so other platforms
    // keep the core default (off).
    // Measured 2026-08-08 (SHAPE.md W-night): a uniform 2-3.5% cycle win on the
    // panel (binarytrees 13.10G->12.81G, kb 5.43G->5.28G, LU 7.64G->7.38G) by
    // cutting dTLB churn from the streaming nursery (dTLB-store misses 3.0M vs
    // vanilla's 0.03M on LU). An explicit MMTK_TRANSPARENT_HUGEPAGES env
    // (already read by MMTKBuilder::new) is honoured: only default when unset.
    if cfg!(target_os = "linux")
        && std::env::var_os("MMTK_TRANSPARENT_HUGEPAGES").is_none()
    {
        assert!(memory_manager::process(
            &mut builder, "transparent_hugepages", "true"));
    }
    // Heap sizing. `heap_size == 0` is the runtime's "dynamic" request (the default,
    // when MMTK_HEAP_SIZE_MB is unset): size the heap to a fixed multiple of the live
    // set after each GC (stock OCaml's `space_overhead`), growing from a small floor up
    // to physical RAM. RSS tracks the live set (vs the old fixed-1 GB heap, ~15x stock
    // footprint) while keeping headroom LINEAR in live — unlike MemBalancer's sqrt rule,
    // which underprovisions large-live-set programs (binarytrees was 3.5x slower under
    // it). A non-zero heap_size pins a fixed heap. An explicit MMTK_GC_TRIGGER env
    // (already read by MMTKBuilder::new) is honoured: we don't override it here.
    let trigger = if heap_size != 0 {
        Some(format!("FixedHeapSize:{}", heap_size))
    } else if std::env::var_os("MMTK_GC_TRIGGER").is_none() {
        // Dynamic-heap floor (GH#6). The floor is the smallest the `live × 2.2` target
        // is allowed to shrink the heap to; for a LOW-LIVE, HIGH-ALLOCATION-RATE program
        // the target collapses to the floor, so the floor decides how often we collect
        // while the program is still allocating. 16 MiB was too low: it let a nursery GC
        // fire during e.g. matmul's matrix-BUILD phase, which PROMOTES the half-built
        // result matrix into mature space; the O(n^3) compute loop that follows then pays
        // the generational WRITE BARRIER on every `res.(i).(j) <- _` write into the now-old
        // matrix (matmul-768: a single such GC inflated instruction count 5.8x → 19.6 s vs
        // 3.1 s; perf-stat confirmed it is instruction inflation, not cache locality).
        // Raising the floor to 32 MiB keeps the canonical quick-panel workloads' transient
        // build footprint in the nursery (0 GCs, full speed) at negligible RSS cost
        // (genuinely tiny programs never commit the floor — it is a LIMIT, not a
        // reservation: nbody/fannkuch/mandelbrot stay at 8 MiB RSS). NOTE: this only moves
        // the cliff to a larger live set (size-1024 matmul still trips one promoting GC);
        // the structural fix (survival/age-driven promotion so an actively-built object is
        // not promoted) is tracked under RQ2. Tunable via MMTK_MIN_HEAP_MB for measurement.
        const DEFAULT_MIN_HEAP_MB: usize = 32;
        let min_heap = std::env::var("MMTK_MIN_HEAP_MB")
            .ok()
            .and_then(|s| s.parse::<usize>().ok())
            .filter(|&mb| mb > 0)
            .unwrap_or(DEFAULT_MIN_HEAP_MB)
            * 1024
            * 1024;
        // heap = live × (1 + overhead/100); 120% ≈ stock OCaml's default space_overhead.
        const OVERHEAD_PCT: usize = 120;
        let ram = physical_memory_bytes();
        let max_heap = if ram > min_heap { ram } else { 64usize << 30 }; // RAM, or 64 GiB if unknown
        Some(format!(
            "SpaceOverheadSize:{},{},{}",
            min_heap, max_heap, OVERHEAD_PCT
        ))
    } else {
        None // respect the user's MMTK_GC_TRIGGER
    };
    if let Some(t) = trigger {
        assert!(
            memory_manager::process(&mut builder, "gc_trigger", &t),
            "failed to set gc_trigger ({})", t
        );
    }

    // Nursery: a *bounded* (absolute) nursery. The major heap is sized separately by the
    // space-overhead trigger above, so the nursery must NOT be a proportion of it (a
    // proportional nursery grows with the heap → footprint blows up and it stops being
    // generational). Bounded keeps it absolute and commit-on-demand, so small programs do
    // not pay the full max. History of the max: 2–8 MiB (too small: hundreds-to-thousands
    // of near-empty minors, GenImmix 1.3–3× slower) → 64 MiB (SCALABILITY.md §10) →
    // **16 MiB** (2026-08-12, SHAPE rounds 26–28): the nursery-policy sweep on the
    // JCC-mitigated builds showed 64 MiB buys binarytrees its 0.83× at the cost of a
    // 1.23× LU outlier (allocation-frontier warmth: a 64 MiB frontier wraps outside the
    // LLC, so fresh-allocation stores are DRAM-cold; NOTES 2026-08-12). 16 MiB is the
    // balanced point — bt/sp/kb within ~10 %, LU 1.14× — trading bt's below-vanilla
    // surplus for panel consistency (the shape-matching goal; per-workload tuning stays
    // available via MMTK_NURSERY). Overridable via MMTK_NURSERY (read by
    // MMTKBuilder::new): only install our default when unset.
    if std::env::var_os("MMTK_NURSERY").is_none() {
        assert!(
            memory_manager::process(&mut builder, "nursery", "Bounded:2097152,16777216"),
            "failed to set default nursery"
        );
        // Per-domain nursery scaling (stock parity: stock's minor-heap capacity is
        // per-domain, N x 2 MiB total). With the default Bounded budget installed,
        // scale it by the live domain count — Bounded:N*2MiB,N*16MiB — latched from
        // the domain registry at spawn/termination and consumed lazily at the next
        // trigger check (see active_plan::update_nursery_scale). An explicit
        // MMTK_NURSERY pin is authoritative and never scaled; opt out of scaling
        // the default with MMTK_NURSERY_PER_DOMAIN=0.
        if std::env::var_os("MMTK_NURSERY_PER_DOMAIN").is_none_or(|v| v != "0") {
            NURSERY_PER_DOMAIN.store(true, Ordering::Relaxed);
        }
    }
    // GC worker count: use mmtk-core's own default (num_cpus::get() = nproc). We do NOT
    // pin a custom default. We previously forced 1 worker to dodge the single-domain minor-GC
    // futex cost (every worker parks/wakes per collection — ~1.37× slower, ~82% of GC-worker
    // CPU on park/contend for minor-bound single-domain work), but that is a band-aid: worker
    // count does NOT fix multi-domain throughput scaling — that is bound by the all-domains
    // stop-the-world, not the thread pool (measured: par_binarytrees anti-scales at BOTH 1 and
    // nproc workers while vanilla scales ~3.6×; see gc/mmtk/NOTES.md 2026-06-24). So pinning 1
    // bought only a single-domain win at the price of deviating from MMTk's default; we keep
    // the MMTk default and treat that futex contention as a documented integration cost.
    // MMTK_THREADS overrides it (e.g. =1 for latency-sensitive single-domain runs); it and the
    // other mmtk-core knobs (MMTK_STRESS_FACTOR, MMTK_IMMIX_ALWAYS_DEFRAG, …) are read from the
    // environment by MMTKBuilder::new.

    let mmtk_instance = memory_manager::mmtk_init::<OCamlVM>(&builder);
    let constraints = mmtk_instance.get_plan().constraints();
    // Whether this plan ever relocates objects. Only moving plans map the
    // forwarding-bits side metadata, so only they may register the spec below.
    let plan_moves = constraints.moves_objects;
    // Mark-compact-style plans (MarkCompact, Compressor) forward objects AFTER a
    // separate liveness/mark pass rather than in-place during the trace, so they do
    // NOT map LOCAL_FORWARDING_BITS_SPEC (they use their own mark / offset-vector
    // metadata). Reading our forwarding-bits spec under those plans is a wild access.
    let forward_after_liveness = constraints.needs_forward_after_liveness;
    SINGLETON
        .set(mmtk_instance)
        .ok()
        .expect("mmtk_ocaml_init called more than once");

    // Publish the heap VA bounds for the trusted classify fast path (slot.rs S1):
    // vm_layout() is fixed once mmtk_init has run. A heap FIELD value in this range
    // is a live MMTk object, one outside it is an OCaml foreign pointer, so a range
    // compare replaces the is_in_mmtk_spaces SFT lookup during scanning on STW plans.
    mmtk_ocaml_common::slot::set_heap_bounds(
        memory_manager::starting_heap_address().as_usize(),
        memory_manager::last_heap_address().as_usize(),
    );

    // Hand the forwarding-bits side-metadata spec to the common crate so
    // FieldSlot::classify can authoritatively distinguish an already-forwarded
    // object's header (now a forwarding pointer) from a genuine Infix_tag header,
    // without this crate needing the VM type. Our object model uses a single fixed
    // layout (forwarding bits on the side), so one spec is all classify needs.
    //
    // ONLY for in-place moving plans that map this spec. Two cases must NOT register
    // it, or classify's is_forwarded() read would be a wild access (SEGV the first
    // time it sees an Infix_tag-looking header):
    //   - non-moving plans (NoGC, MarkSweep): never forward, never map the spec;
    //   - mark-compact plans (MarkCompact, Compressor): forward after the liveness
    //     pass, so during the trace headers are still genuine OCaml headers and the
    //     spec is unmapped. needs_forward_after_liveness flags exactly these.
    // Leaving the spec unset makes is_forwarded() return false, which is correct in
    // both cases: nothing is forwarded in-place during the trace, so every
    // Infix_tag header the scan sees is genuine.
    if plan_moves && !forward_after_liveness {
        mmtk_ocaml_common::slot::set_forwarding_bits_spec(
            *<crate::object_model::VMObjectModel as mmtk::vm::ObjectModel<OCamlVM>>::LOCAL_FORWARDING_BITS_SPEC
                .as_spec()
                .extract_side_spec(),
        );
    }
    // Value-range forwarding discriminator (all plans): a header word >= heap
    // start is a forwarding pointer, below it a genuine header. Registered
    // unconditionally — for never-in-place-forwarding plans the check simply
    // always reads a genuine header (false), matching the unset-spec answer.
    mmtk_ocaml_common::slot::set_heap_range_start(
        mmtk::util::heap::vm_layout::vm_layout().heap_start.as_usize(),
    );
}

/// Start MMTk GC worker threads.  Call once after `mmtk_ocaml_init`, before
/// any allocation.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_initialize_collection(tls: usize) {
    let tls = VMThread(OpaquePointer::from_address(unsafe { Address::from_usize(tls) }));
    memory_manager::initialize_collection::<OCamlVM>(mmtk(), tls);
}

// ── Mutator (domain) lifecycle ────────────────────────────────────────────

/// Bind a new OCaml 5.x domain as an MMTk mutator.
/// `domain_state_addr` — the address of the domain's `caml_domain_state` struct.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_bind_mutator(domain_state_addr: usize) -> *mut libc::c_void {
    let tls = VMMutatorThread(VMThread(OpaquePointer::from_address(unsafe {
        Address::from_usize(domain_state_addr)
    })));
    let mutator = memory_manager::bind_mutator(mmtk(), tls);
    let raw = Box::into_raw(mutator);
    register_mutator(domain_state_addr, raw);
    raw as *mut libc::c_void
}

/// Destroy the mutator for a terminating OCaml 5.x domain.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_destroy_mutator(mutator: *mut libc::c_void) {
    let mutator_ptr = mutator as *mut mmtk::Mutator<OCamlVM>;
    deregister_by_ptr(mutator_ptr);
    // Reconstruct the Box so the allocation is freed after destroy_mutator runs.
    let mut mutator_box = unsafe { Box::from_raw(mutator_ptr) };
    memory_manager::destroy_mutator(&mut *mutator_box);
    // mutator_box drops here, freeing the Mutator allocation.
}

// ── Allocation ────────────────────────────────────────────────────────────

/// Allocate an OCaml block.  Writes the header and returns a pointer to field 0.
///
/// `wosize` — number of word-sized fields; `tag` — OCaml block tag (0..255);
/// `semantics` — 0 Default, 1 Immortal, 2 Los, 6 NonMoving.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_alloc(
    mutator: *mut libc::c_void,
    wosize: usize,
    tag: usize,
    semantics: usize,
) -> *mut libc::c_void {
    let mutator = unsafe { &mut *(mutator as *mut mmtk::Mutator<OCamlVM>) };
    let total_bytes = (wosize + 1) * WORD_SIZE;
    let semantics = match semantics {
        0 => AllocationSemantics::Default,
        1 => AllocationSemantics::Immortal,
        2 => AllocationSemantics::Los,
        6 => AllocationSemantics::NonMoving,
        _ => AllocationSemantics::Default,
    };

    let alloc_start: Address =
        memory_manager::alloc::<OCamlVM>(mutator, total_bytes, WORD_SIZE, 0, semantics);

    // Heap exhausted: MMTk has already collected, called VMCollection::out_of_memory
    // (which returns rather than aborting), and handed us a null address. Propagate
    // null so the C alloc wrapper raises OCaml's Out_of_memory from a C frame —
    // raising here would longjmp through MMTk's Rust frames.
    if alloc_start.is_zero() {
        return std::ptr::null_mut();
    }

    let header = make_header(wosize, tag as u8);
    unsafe { alloc_start.store(header) };

    let obj_ref = alloc_start + OBJECT_REF_OFFSET;
    let object = unsafe { ObjectReference::from_raw_address_unchecked(obj_ref) };
    memory_manager::post_alloc::<OCamlVM>(mutator, object, total_bytes, semantics);

    // Max_young_wosize pretenuring: NonMoving-semantics objects are born in
    // the MATURE Immix space (stock allocates this band straight into the
    // major heap). They must be born UNLOGGED so the generational object
    // barrier logs their first young-pointer store into the remembered set —
    // the same treatment PromoteToMature's post_copy gives promoted objects.
    if matches!(semantics, AllocationSemantics::NonMoving) {
        use mmtk::vm::ObjectModel;
        <OCamlVM as mmtk::vm::VMBinding>::VMObjectModel::GLOBAL_LOG_BIT_SPEC
            .mark_byte_as_unlogged::<OCamlVM>(object, std::sync::atomic::Ordering::Relaxed);
    }

    obj_ref.to_mut_ptr::<libc::c_void>()
}

/// Native TLAB refill (nursery aliasing).
///
/// Hands the OCaml runtime a contiguous region `[*out_start, *out_end)` to use as
/// its "young" nursery — the region *is* (part of) an MMTk block backing the
/// plan's **Default** allocator. Called from `caml_alloc_small_dispatch` in place
/// of a minor GC when the inlined native fast-path exhausts the current region.
///
/// Two TLAB-capable allocator shapes are supported, selected by the active plan's
/// `Default` allocator mapping:
///   - **`Immix(_)`** (Immix / StickyImmix): the region is an *in-place* Immix
///     block; nursery objects are ordinary Immix-space objects that do not move at
///     a (sticky) collection. Reclaimed by Immix's mark-region sweep.
///   - **`BumpPointer(_)`** (GenImmix / GenCopy / SemiSpace / NoGC): the region is
///     a plain bump buffer over a `CopySpace`/nursery (or NoGC's never-collected
///     space). For GenImmix/GenCopy it is the **copy-nursery**; at a *minor* GC the
///     nursery survivors are **evacuated** to the mature space and the nursery is
///     reset wholesale; the next refill hands a fresh nursery block. For SemiSpace
///     it is the to-space; a (whole-heap) collection evacuates survivors to the
///     other semispace. Native young objects therefore MOVE at such a collection —
///     they are managed objects traced from the domain's roots (registers/stack/
///     `gc_regs` via `caml_scan_stack`), and those roots are reported as updatable
///     `FieldSlot`s on every collection (the same machinery Immix defrag uses for
///     mature objects), so the moving-root fixup already covers these evacuation
///     paths. (NoGC never collects, so nothing moves.)
///
/// `MarkCompact(_)` is deliberately NOT matched even though it bump-allocates
/// internally: its `MarkCompactAllocator` reserves a per-object header word (the
/// allocator requests `size + HEADER_RESERVED_IN_BYTES` and returns the cell at
/// `+HEADER_RESERVED`, leaving a word before each object for a forwarding pointer)
/// and the space finds/relocates objects by linear-scanning per-object VO bits.
/// The inlined native fast path bump-fills objects back-to-back with neither the
/// reserved word nor a VO bit (it bypasses `post_alloc`), so an aliased MarkCompact
/// region would be unscannable/uncompactable. See `caml_mmtk_domain_init`.
///
/// Either way we drive the Default allocator's small/bump path to acquire fresh
/// space of at least `min_bytes` (its slow path polls for a GC on exhaustion —
/// for a generational plan that GC is a nursery evacuation), then advance the
/// allocator's cursor to the region limit so MMTk treats the whole region as
/// consumed and direct MMTk allocations (`caml_alloc_shr` → `mmtk_ocaml_alloc`),
/// which share this same Default allocator, do not bump into the region OCaml
/// fills top-down.
///
/// No per-object `post_alloc` is needed: objects OCaml writes into the region are
/// ordinary managed objects, traced from roots (we don't enable the `vo_bit`
/// feature, so `post_alloc` is a no-op anyway). Bump direction is irrelevant to
/// both reclamation models.
///
/// Returns `true` and fills the out-params on success. Returns `false` on heap
/// exhaustion (caller raises `Out_of_memory`) or if the Default allocator is
/// neither an Immix nor a plain bump allocator (MarkSweep's free-list, or
/// MarkCompact's header-reserving bump allocator — see above; bytecode falls back
/// to the per-object alloc path; native aborts at startup).
/// Whether the default Bounded nursery budget is scaled by the live domain count
/// (set once at init; read by active_plan::update_nursery_scale at domain
/// registration/deregistration).
static NURSERY_PER_DOMAIN: AtomicBool = AtomicBool::new(false);

pub(crate) fn nursery_per_domain_scaling() -> bool {
    NURSERY_PER_DOMAIN.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn mmtk_ocaml_refill_tlab(
    mutator: *mut libc::c_void,
    min_bytes: usize,
    out_start: *mut usize,
    out_end: *mut usize,
) -> bool {
    refill_tlab(mutator, min_bytes, out_start, out_end, None)
}

/// The first TLAB refill of a domain being created (`caml_mmtk_domain_init`).
/// That thread holds a binding slot, which a collection waits for, so this
/// refill must never block for a collection: it does not wait at a GC poll
/// (`at_safepoint: false`) and may go past the heap limit
/// (`allow_overcommit: true`) by at most one block. A collection it requests
/// starts once the slot is released, moments later.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_refill_tlab_at_bind(
    mutator: *mut libc::c_void,
    min_bytes: usize,
    out_start: *mut usize,
    out_end: *mut usize,
) -> bool {
    let options = AllocationOptions {
        allow_overcommit: true,
        at_safepoint: false,
        allow_oom_call: false,
    };
    refill_tlab(mutator, min_bytes, out_start, out_end, Some(options))
}

fn refill_tlab(
    mutator: *mut libc::c_void,
    min_bytes: usize,
    out_start: *mut usize,
    out_end: *mut usize,
    options: Option<AllocationOptions>,
) -> bool {
    let mutator = unsafe { &mut *(mutator as *mut mmtk::Mutator<OCamlVM>) };

    let selector =
        memory_manager::get_allocator_mapping::<OCamlVM>(mmtk(), AllocationSemantics::Default);

    // The acquisition logic is identical for both TLAB-capable allocator shapes —
    // probe one word to take the small/bump slow path (its block acquisition polls
    // for a GC on exhaustion; for a generational plan that GC is a nursery
    // evacuation), read `bump_pointer.{cursor,limit}`, eject the rest of the run,
    // and retry if it was too small for the triggering object. The only difference
    // is the concrete allocator type, so a macro stamps out the same loop for each.
    //
    // Why a one-word probe, not `min_bytes`: for `ImmixAllocator` an allocation
    // larger than a line takes the `overflow_alloc` path, which populates the
    // inaccessible `large_bump_pointer` instead of the `pub bump_pointer` we read,
    // handing OCaml a bogus region. A one-word probe always stays on the small
    // path. `BumpAllocator` (GenImmix/GenCopy nursery) has a single `bump_pointer`
    // and no overflow path, but the one-word probe is correct for it too.
    macro_rules! refill_with {
        ($ty:ty) => {{
            let allocator =
                unsafe { mutator.allocator_impl_mut::<$ty>(selector) };
            const PROBE: usize = WORD_SIZE;
            loop {
                let result = match options {
                    None => Allocator::alloc(allocator, PROBE, WORD_SIZE, 0),
                    Some(o) => Allocator::alloc_with_options(allocator, PROBE, WORD_SIZE, 0, o),
                };
                if result.is_zero() {
                    return false; // heap exhausted after a GC
                }
                let limit = allocator.bump_pointer.limit;
                // Eject the rest of this block/run from MMTk's bump view either
                // way: OCaml owns [result, limit) exclusively if we take it, and a
                // too-small run must be abandoned so the next probe slow-paths to
                // fresh space.
                allocator.bump_pointer.cursor = limit;
                if limit - result >= min_bytes {
                    unsafe {
                        *out_start = result.as_usize();
                        *out_end = limit.as_usize();
                    }
                    return true;
                }
                // Region too small for the triggering object: retry for a larger
                // one. A clean block (32 KiB) satisfies any Max_young_wosize
                // object, so the loop terminates (or returns false on OOM above).
            }
        }};
    }

    match selector {
        // Immix / StickyImmix: in-place Immix block (nursery objects don't move at
        // a collection).
        AllocatorSelector::Immix(_) => refill_with!(ImmixAllocator<OCamlVM>),
        // GenImmix / GenCopy / SemiSpace / NoGC: a plain BumpAllocator over a
        // CopySpace/nursery (or NoGC's never-collected space). For the moving
        // plans, native young objects move at a collection (minor GC for the
        // generational ones, whole-heap copy for SemiSpace); their roots
        // (registers/stack/gc_regs) are reported as updatable FieldSlots on every
        // collection, the same machinery Immix defrag uses, so the moving-root
        // fixup already covers these evacuation paths. NoGC never collects.
        AllocatorSelector::BumpPointer(_) => refill_with!(BumpAllocator<OCamlVM>),
        // No bump/Immix Default allocator: MarkSweep's free-list, or MarkCompact's
        // MarkCompactAllocator (a header-reserving bump allocator whose objects need
        // a per-object reserved word + VO bit the inlined fast path can't produce;
        // see the doc comment). Bytecode falls back to the per-object alloc path;
        // native aborts at startup.
        _ => false,
    }
}

/// Generational write barrier (region form). Records that `count` value-sized
/// slots starting at `start` may now hold pointers into the nursery, so a young
/// collection scans them. Used for both scalar field writes (`count == 1`,
/// remembering the slot — OCaml's `caml_modify` gives a field address, not the
/// object) and array blits. A no-op for non-generational plans (NoBarrier).
#[no_mangle]
pub extern "C" fn mmtk_ocaml_region_barrier(
    mutator: *mut libc::c_void,
    start: usize,
    count: usize,
) {
    let mutator = unsafe { &mut *(mutator as *mut mmtk::Mutator<OCamlVM>) };
    let start = unsafe { Address::from_usize(start) };
    let dst = OCamlMemorySlice::from_slots(start, count);
    // The gen barrier's region path ignores src; pass an empty slice.
    let src = OCamlMemorySlice::from_slots(start, 0);
    memory_manager::memory_region_copy_post::<OCamlVM>(mutator, src, dst);
}

/// SATB (snapshot-at-the-beginning) deletion write barrier for the concurrent
/// plan (ConcurrentImmix). Greys the OLD referents currently held in `count`
/// value-sized slots starting at `start`, so concurrent marking still reaches an
/// object whose only live edge is about to be overwritten. **MUST be called
/// BEFORE the store**, while the slots still hold the old values.
///
/// We use mmtk-core's `memory_region_copy_pre` slot-granularity path
/// (`SATBBarrier::memory_region_copy_pre` -> `memory_region_copy_slow`), which for
/// each slot loads the old value via `FieldSlot::load` (filtering immediates /
/// foreign / null and redirecting infix pointers to their parent) and pushes it to
/// this mutator's SATB buffer. OCaml's `caml_modify` hands a field address, not the
/// containing object, so the object-granularity `object_reference_write_pre` path
/// does not fit; the slot path needs only `(start, count)` -- exactly OCaml's
/// existing region-barrier shape.
///
/// Outside concurrent marking the buffered values are simply discarded
/// (`should_create_satb_packets` is false), so the call is cheap when no GC is in
/// the marking phase. It is the binding's job to call this only on the concurrent
/// plan; the C side gates on `caml_mmtk_concurrent`.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_satb_barrier(
    mutator: *mut libc::c_void,
    start: usize,
    count: usize,
) {
    let mutator = unsafe { &mut *(mutator as *mut mmtk::Mutator<OCamlVM>) };
    let start = unsafe { Address::from_usize(start) };
    // Pre-write: the slots are loaded both now (old value: SATB grey, LXR
    // decrement) and, for LXR, at the next RC pause (new value: the buffered
    // increment), so they must classify at load time (GH issue 26).
    let dst = OCamlMemorySlice::from_slots_deferred(start, count);
    // SATB pre-write path ignores `src`; pass an empty slice.
    let src = OCamlMemorySlice::from_slots_deferred(start, 0);
    memory_manager::memory_region_copy_pre::<OCamlVM>(mutator, src, dst);
}

/// Acquire the per-continuation scan lock (BLOCKING) for the continuation block at
/// `cont_addr`. Called from the resume path (`caml_continuation_use_noexc`) BEFORE
/// it takes the fiber stack and switches onto it, so a resume never races a GC
/// worker that is concurrently scanning this same continuation's stack (the worker
/// holds the lock for the duration of its scan; this blocks until it finishes).
/// Mirrors vanilla `caml_darken_cont`'s SPIN_WAIT on the NOT_MARKABLE header status.
/// Pair with `mmtk_ocaml_cont_unlock`. Only meaningful on the concurrent plan; the
/// C caller gates the call on `caml_mmtk_concurrent`.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_cont_lock(cont_addr: usize) {
    crate::cont_lock::lock(cont_addr);
}

/// Describe the young range and the marking flag for the runtime's
/// barrier pre-filter. Fills `out[0..3]` with young start, young end and the
/// address of the plan's marking flag (one byte, 0 or 1). False when the plan
/// cannot be filtered this way; the runtime then calls the barriers as before.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_barrier_filter_info(out: *mut usize) -> bool {
    let info = crate::mmtk()
        .get_plan()
        .concurrent()
        .and_then(|c| c.barrier_filter_info());
    match info {
        Some((lo, hi, flag)) => {
            unsafe {
                *out = lo.as_usize();
                *out.add(1) = hi.as_usize();
                *out.add(2) = flag as *const std::sync::atomic::AtomicBool as usize;
            }
            true
        }
        None => false,
    }
}

/// Release the per-continuation scan lock acquired by `mmtk_ocaml_cont_lock`.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_cont_unlock(cont_addr: usize) {
    crate::cont_lock::unlock(cont_addr);
}

/// True iff the concurrent plan (ConcurrentImmix) is currently in its concurrent
/// marking phase (between InitialMark resume and FinalMark). Used by the resume
/// path to decide whether a continuation's stack needs an SATB snapshot before the
/// resume deletes the cont->stack edge. Returns false for non-concurrent plans and
/// when no marking is in flight (cheap branch — no snapshot/lock cost off the
/// marking window).
#[no_mangle]
pub extern "C" fn mmtk_ocaml_concurrent_marking_active() -> bool {
    mmtk()
        .get_plan()
        .concurrent()
        .map(|p| p.concurrent_work_in_progress())
        .unwrap_or(false)
}

/// RQ8 (ocaml-mmtk): set whether allocation-time zero-fill is performed. Process
/// global; default is `true` (zero — safe for every plan). The runtime calls this
/// once at init, **before any allocation**, with `zeroed = false` for stop-the-world
/// Immix-family plans (OCaml fully initializes every block before the next
/// GC-observable safepoint, so eager zeroing is a redundant double-write) and
/// `zeroed = true` for ConcurrentImmix (a concurrent marker can observe the
/// header-written / fields-unwritten window, so zeroing must stay on there).
#[no_mangle]
pub extern "C" fn mmtk_ocaml_set_alloc_zeroed(zeroed: bool) {
    memory_manager::set_alloc_zeroed(zeroed);
}

/// Deregister a terminating domain (by its caml_domain_state address) so the
/// stop-the-world code no longer waits for it.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_deregister_domain(domain_state_addr: usize) {
    crate::active_plan::deregister_by_addr(domain_state_addr);
}

// ── GC control ────────────────────────────────────────────────────────────

#[no_mangle]
pub extern "C" fn mmtk_ocaml_handle_user_collection_request(domain_state_addr: usize) {
    let tls = VMMutatorThread(VMThread(OpaquePointer::from_address(unsafe {
        Address::from_usize(domain_state_addr)
    })));
    // OCaml's Gc.major/full_major/compact route here. They are FULL-heap collections
    // by contract, so request force=true (collect even if the trigger says not yet)
    // and exhaustive=true (full heap). The exhaustive flag matters under generational
    // plans (StickyImmix/GenImmix): without it a user GC is a nursery collection, so
    // mature/large-object-space objects are never re-traced — a weakly-reachable
    // mature object then never gets reclaimed and its weak ref never clears (e.g.
    // regression/pr5233). Immix is non-generational so every GC is already full; this
    // makes StickyImmix match.
    //
    // The request returns once a pause that stopped this domain has completed
    // (block_for_gc -> park_until_resumed). On a generational STW plan that
    // pause can still be a NURSERY collection: if another domain's request was
    // already scheduled and its pause kind decided, ours coalesces onto it, and
    // end_of_gc then overwrites the full-heap request. Repeat until a full-heap
    // pause has completed. The count is read while this domain is RUNNING, so
    // no pause has passed its stop barrier yet and any later increment is a
    // full-heap pause that stopped the world after this call. Concurrent plans
    // are excluded: their full count moves only when a whole cycle ends, which
    // can take many pauses; for them (and for every non-generational plan) one
    // completed pause is what this returns after.
    let plan = mmtk().get_plan();
    let retry = plan.generational().is_some() && plan.concurrent().is_none();
    let full_before = crate::collection::mmtk_ocaml_gc_count();
    while mmtk().handle_user_collection_request(tls, true, true)
        && retry
        && !crate::collection::in_forked_child()
        && crate::collection::mmtk_ocaml_gc_count() == full_before
    {}
}

/// Like `mmtk_ocaml_handle_user_collection_request`, but NON-exhaustive: request a
/// forced collection without forcing full heap. Under the generational plans this
/// yields a NURSERY collection — exactly what the domain-termination path needs
/// (promote the global-rooted `Finished(...)` result out of the nursery before it
/// is published to the joiner; GH#3/issue #31). The old path requested
/// exhaustive=true, i.e. a WHOLE-HEAP STW collection per Domain termination —
/// measured to be the dominant multi-domain scaling pathology on spawn-heavy
/// programs (one full GC per spawn: 8/260/807 full GCs at d=1/8/24 on the
/// compute par benches where promotion is otherwise ~zero; SCALABILITY.md
/// UPDATE 4/5). Non-generational plans collect whole-heap on any GC, so their
/// behaviour is unchanged.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_handle_user_minor_collection_request(domain_state_addr: usize) {
    let tls = VMMutatorThread(VMThread(OpaquePointer::from_address(unsafe {
        Address::from_usize(domain_state_addr)
    })));
    mmtk().handle_user_collection_request(tls, true, false);
}

// ── Object queries ────────────────────────────────────────────────────────

/// Total number of objects relocated by copying collection so far (Immix
/// defrag, etc.). Lets the runtime confirm/report that movement happened.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_objects_copied() -> usize {
    mmtk_ocaml_common::object_model::OBJECTS_COPIED.load(std::sync::atomic::Ordering::Relaxed)
}

/// Pin an OCaml block so a moving collection will not relocate it. Used for the
/// interim weak/ephemeron handling: `caml_mmtk_scan_ephe_roots` reports the
/// *interior field slots* of ephemeron/weak-array blocks as roots, which would go
/// stale if the block itself were relocated under a moving plan (Immix defrag,
/// GenImmix, …). Pinning the block keeps those slot addresses valid (its fields
/// are still updated in place when their targets move). No-op (returns false) for
/// addresses outside MMTk spaces or under non-moving plans where pinning is inert.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_pin_object(addr: *const libc::c_void) -> bool {
    let address = Address::from_ptr(addr);
    let object = unsafe { ObjectReference::from_raw_address_unchecked(address) };
    if !memory_manager::is_in_mmtk_spaces(object) {
        return false;
    }
    memory_manager::pin_object(object)
}

#[no_mangle]
pub extern "C" fn mmtk_ocaml_is_in_mmtk_spaces(addr: *const libc::c_void) -> bool {
    let addr = Address::from_ptr(addr);
    memory_manager::is_in_mmtk_spaces(unsafe {
        ObjectReference::from_raw_address_unchecked(addr)
    })
}

/// LXR (issue #31): durably keep `addr` and its transitive children alive under the LXR
/// reference-counting plan, applied synchronously at domain termination BEFORE the domain
/// deregisters and its nursery block can be swept/reused. Under LXR the just-built `Finished(Ok
/// result)` chain has RC 0 (nothing has incremented it) and would be freed by
/// `sweep_nursery_blocks` before the joiner reads `term_sync.state` -- SIGSEGV in `Domain.join`.
/// This bumps RC >= 1 on the whole chain so it survives. Returns false (no-op) for non-LXR plans:
/// they promote the result via the `caml_mmtk_collect` path in `sync_and_terminate` instead.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_lxr_keep_alive(addr: *const libc::c_void) -> bool {
    let object = unsafe {
        ObjectReference::from_raw_address_unchecked(Address::from_ptr(addr))
    };
    memory_manager::lxr_keep_alive_recursive(mmtk(), object)
}

/// LXR: the continuation `cont` is being resumed; `targets[0..n]` are the values held by its
/// suspended stack (collected by the runtime with `caml_scan_stack`; immediates and NULL are
/// skipped here). Defers one decrement per referent when `cont` was promoted, see
/// `memory_manager::lxr_continuation_resumed`; `n == 0` just asks whether that is needed.
/// Returns false for other plans and for a continuation with a zero count.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_lxr_continuation_resumed(
    cont: *const libc::c_void,
    targets: *const usize,
    n: usize,
) -> bool {
    let cont = unsafe { ObjectReference::from_raw_address_unchecked(Address::from_ptr(cont)) };
    let raw: &[usize] = if n == 0 {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(targets, n) }
    };
    let objs: Vec<ObjectReference> = raw
        .iter()
        .filter(|v| **v != 0 && **v & 1 == 0)
        .map(|v| unsafe { ObjectReference::from_raw_address_unchecked(Address::from_usize(*v)) })
        .collect();
    memory_manager::lxr_continuation_resumed(mmtk(), cont, &objs)
}

/// True iff `addr` is an object currently residing in the generational NURSERY
/// (young space). False for mature objects and for every non-generational plan
/// (which has no nursery). Used by the domain-termination path (issue #31) to
/// confirm the just-allocated `Finished(...)` result has actually been PROMOTED
/// out of the nursery by caml_mmtk_collect() before it is published to the joiner
/// -- the user collection request can coalesce onto an in-flight GC that already
/// passed its root scan of this domain, returning without promoting the result;
/// the C side loops collect-then-recheck until this returns false.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_is_in_nursery(addr: *const libc::c_void) -> bool {
    let object =
        unsafe { ObjectReference::from_raw_address_unchecked(Address::from_ptr(addr)) };
    crate::mmtk()
        .get_plan()
        .generational()
        .map_or(false, |g| g.is_object_in_nursery(object))
}

// ── Finalizers (custom-block Custom_operations.finalize) ───────────────────
// OCaml custom blocks (Bigarray, Int64, channels, marshalled blocks…) carry a C
// `finalize` op that the stock GC runs on sweep. Under MMTk we register each such
// block with MMTk's finalizer queue at allocation (caml_alloc_custom) and, after a
// GC, drain the now-dead ones and run their finalize op. `FinalizableType` is
// `ObjectReference` (see reference_glue.rs), which MMTk keeps alive + forwards
// until retrieved. Gated on MMTK_WEAK_REFS at the C call sites.

/// Register a block with MMTk's finalizer queue. The object is kept alive (and
/// forwarded under a moving plan) until it is unreachable, then returned by
/// `mmtk_ocaml_poll_finalizable`.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_add_finalizer(addr: *const libc::c_void) {
    let object =
        unsafe { ObjectReference::from_raw_address_unchecked(Address::from_ptr(addr)) };
    memory_manager::add_finalizer(mmtk(), object);
}

/// Pop one ready-to-finalize object (unreachable since the last GC), resurrected
/// and valid for the finalize call. Returns its address, or 0 when the queue is
/// empty. The caller runs the block's `finalize` op and drops the reference.
#[no_mangle]
pub extern "C" fn mmtk_ocaml_poll_finalizable() -> usize {
    match memory_manager::get_finalized_object(mmtk()) {
        Some(object) => object.to_raw_address().as_usize(),
        None => 0,
    }
}

// ── Heap statistics (for Gc.stat / Gc.quick_stat) ──────────────────────────
// MMTk accounts memory in pages, so these are page-granular.

/// Total heap size in bytes (the configured/grown heap — Gc.stat `heap_words`).
#[no_mangle]
pub extern "C" fn mmtk_ocaml_total_bytes() -> usize {
    memory_manager::total_bytes(mmtk())
}

/// Bytes currently in use (live + retained pages — a proxy for `live_words`;
/// exact live bytes would need the count-live-bytes GC option).
#[no_mangle]
pub extern "C" fn mmtk_ocaml_used_bytes() -> usize {
    memory_manager::used_bytes(mmtk())
}

/// Free bytes in the heap (Gc.stat `free_words`).
#[no_mangle]
pub extern "C" fn mmtk_ocaml_free_bytes() -> usize {
    memory_manager::free_bytes(mmtk())
}
