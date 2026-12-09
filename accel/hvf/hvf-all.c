/*
 * QEMU Hypervisor.framework support
 *
 * This work is licensed under the terms of the GNU GPL, version 2.  See
 * the COPYING file in the top-level directory.
 *
 * Contributions after 2012-01-13 are licensed under the terms of the
 * GNU GPL, version 2 or (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/qapi-visit-common.h"
#include "accel/accel-ops.h"
#include "exec/cpu-common.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/hvf.h"
#include "system/hvf_int.h"
#include "hw/core/cpu.h"
#include "hw/core/boards.h"
#include "trace.h"
#include "qemu/thread.h"
#include "qemu/rcu.h"
#include "system/ramblock.h"
#include "system/ramlist.h"
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

bool hvf_allowed;
void hvf_start_host_map_sweep(void);    /* Jacket: below */
bool hvf_kernel_irqchip;
bool hvf_nested_virt;
static bool hvf_kernel_irqchip_override;

void hvf_nested_virt_enable(bool nested_virt)
{
    hvf_nested_virt = nested_virt;
}

const char *hvf_return_string(hv_return_t ret)
{
    switch (ret) {
    case HV_SUCCESS:      return "HV_SUCCESS";
    case HV_ERROR:        return "HV_ERROR";
    case HV_BUSY:         return "HV_BUSY";
    case HV_BAD_ARGUMENT: return "HV_BAD_ARGUMENT";
    case HV_NO_RESOURCES: return "HV_NO_RESOURCES";
    case HV_NO_DEVICE:    return "HV_NO_DEVICE";
    case HV_UNSUPPORTED:  return "HV_UNSUPPORTED";
    case HV_DENIED:       return "HV_DENIED";
    default:              return "[unknown hv_return value]";
    }
}

void assert_hvf_ok_impl(hv_return_t ret, const char *file, unsigned int line,
                        const char *exp)
{
    if (ret == HV_SUCCESS) {
        return;
    }

    error_report("Error: %s = %s (0x%x, at %s:%u)",
        exp, hvf_return_string(ret), ret, file, line);

    abort();
}

static void do_hv_vm_protect(hwaddr start, size_t size,
                             hv_memory_flags_t flags)
{
    intptr_t page_mask = qemu_real_host_page_mask();
    hv_return_t ret;

    trace_hvf_vm_protect(start, size, flags,
                         flags & HV_MEMORY_READ  ? 'R' : '-',
                         flags & HV_MEMORY_WRITE ? 'W' : '-',
                         flags & HV_MEMORY_EXEC  ? 'X' : '-');
    g_assert(!((uintptr_t)start & ~page_mask));
    g_assert(!(size & ~page_mask));

    ret = hv_vm_protect(start, size, flags);
    assert_hvf_ok(ret);
}

void hvf_protect_clean_range(hwaddr addr, size_t size)
{
    do_hv_vm_protect(addr, size, HV_MEMORY_READ | HV_MEMORY_EXEC);
}

void hvf_unprotect_dirty_range(hwaddr addr, size_t size)
{
    do_hv_vm_protect(addr, size,
                     HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
}

static void hvf_set_phys_mem(MemoryRegionSection *section, bool add)
{
    MemoryRegion *area = section->mr;
    bool writable = !area->readonly && !area->rom_device;
    hv_memory_flags_t flags;
    uint64_t page_size = qemu_real_host_page_size();
    uint64_t gpa = section->offset_within_address_space;
    uint64_t size = int128_get64(section->size);
    hv_return_t ret;
    void *mem;

    if (!memory_region_is_ram(area)) {
        if (writable) {
            return;
        } else if (!memory_region_is_romd(area)) {
            /*
             * If the memory device is not in romd_mode, then we actually want
             * to remove the hvf memory slot so all accesses will trap.
             */
             add = false;
        }
    }

    if (!QEMU_IS_ALIGNED(size, page_size) ||
        !QEMU_IS_ALIGNED(gpa, page_size)) {
        /* Not page aligned, so we can not map as RAM */
        add = false;
    }

    if (!add) {
        trace_hvf_vm_unmap(gpa, size);
        ret = hv_vm_unmap(gpa, size);
        assert_hvf_ok(ret);
        return;
    }

    flags = HV_MEMORY_READ | HV_MEMORY_EXEC | (writable ? HV_MEMORY_WRITE : 0);
    if (memory_region_is_ram_device(area)) {
        /* Device memory (a passed-through BAR): never executable. Mapping it with HV_MEMORY_EXEC is
         * reported to panic the host (scottjg, 2026). */
        flags &= ~HV_MEMORY_EXEC;
    }
    mem = memory_region_get_ram_ptr(area) + section->offset_within_region;

    trace_hvf_vm_map(gpa, size, mem, flags,
                     flags & HV_MEMORY_READ ?  'R' : '-',
                     flags & HV_MEMORY_WRITE ? 'W' : '-',
                     flags & HV_MEMORY_EXEC ?  'X' : '-');
    ret = hv_vm_map(mem, gpa, size, flags);
    assert_hvf_ok(ret);
}

static void hvf_log_start(MemoryListener *listener,
                          MemoryRegionSection *section, int old, int new)
{
    assert(new != 0);
    if (old == 0) {
        hvf_protect_clean_range(section->offset_within_address_space,
                                int128_get64(section->size));
    }
}

static void hvf_log_stop(MemoryListener *listener,
                         MemoryRegionSection *section, int old, int new)
{
    assert(old != 0);
    if (new == 0) {
        hvf_unprotect_dirty_range(section->offset_within_address_space,
                                  int128_get64(section->size));
    }
}

static void hvf_log_clear(MemoryListener *listener,
                          MemoryRegionSection *section)
{
    /*
     * The dirty page bits within section are being cleared.
     * Some number of those pages may have been dirtied and
     * the write permission enabled.  Reset the range read-only.
     */
    hvf_protect_clean_range(section->offset_within_address_space,
                            int128_get64(section->size));
}

static void hvf_region_add(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    hvf_set_phys_mem(section, true);
}

static void hvf_region_del(MemoryListener *listener,
                           MemoryRegionSection *section)
{
    hvf_set_phys_mem(section, false);
}

static MemoryListener hvf_memory_listener = {
    .name = "hvf",
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
    .region_add = hvf_region_add,
    .region_del = hvf_region_del,
    .log_start = hvf_log_start,
    .log_stop = hvf_log_stop,
    .log_clear = hvf_log_clear,
};

static int hvf_accel_init(AccelState *as, MachineState *ms)
{
    hv_return_t ret;
    HVFState *s = HVF_STATE(as);
    int pa_range = 36;
    MachineClass *mc = MACHINE_GET_CLASS(ms);


    if (mc->get_physical_address_range) {
        pa_range = mc->get_physical_address_range(ms,
            hvf_arch_get_default_ipa_bit_size(), hvf_arch_get_max_ipa_bit_size());
        if (pa_range < 0) {
            return -EINVAL;
        }
    }

    if (mc->get_kernel_irqchip_default) {
        bool kernel_irqchip_default = mc->get_kernel_irqchip_default(ms);
        if (!hvf_kernel_irqchip_override) {
            hvf_kernel_irqchip = kernel_irqchip_default;
        }
    }

    ret = hvf_arch_vm_create(ms, (uint32_t)pa_range);
    if (ret == HV_DENIED) {
        error_report("Could not access HVF. Is the executable signed"
                     " with com.apple.security.hypervisor entitlement?");
        exit(1);
    }
    assert_hvf_ok(ret);

    as->gdbstub.sstep_flags = SSTEP_ENABLE | SSTEP_NOIRQ;

    QTAILQ_INIT(&s->hvf_sw_breakpoints);

    hvf_state = s;
    memory_listener_register(&hvf_memory_listener, &address_space_memory);
    hvf_start_host_map_sweep();         /* Jacket: see below; it first waits, so RAM is in place by then */

    return hvf_arch_init();
}

static void hvf_set_kernel_irqchip(Object *obj, Visitor *v,
                                   const char *name, void *opaque,
                                   Error **errp)
{
    OnOffSplit mode;

    hvf_kernel_irqchip_override = true;
    if (!visit_type_OnOffSplit(v, name, &mode, errp)) {
        return;
    }

    switch (mode) {
    case ON_OFF_SPLIT_ON:
#ifdef HOST_X86_64
        /* macOS 12 onwards exposes an HVF virtual APIC. */
        error_setg(errp, "HVF: kernel irqchip is not currently implemented for x86.");
        break;
#else
        hvf_kernel_irqchip = true;
        break;
#endif

    case ON_OFF_SPLIT_OFF:
        hvf_kernel_irqchip = false;
        break;

    case ON_OFF_SPLIT_SPLIT:
        error_setg(errp, "HVF: split irqchip is not supported on HVF.");
        break;

    default:
        /*
         * The value was checked in visit_type_OnOffSplit() above. If
         * we get here, then something is wrong in QEMU.
         */
        abort();
    }
}

static void hvf_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    ac->name = "HVF";
    ac->init_machine = hvf_accel_init;
    ac->allowed = &hvf_allowed;
    hvf_kernel_irqchip_override = false;
    hvf_kernel_irqchip = false;
    object_class_property_add(oc, "kernel-irqchip", "on|off|split",
        NULL, hvf_set_kernel_irqchip,
        NULL, NULL);
    object_class_property_set_description(oc, "kernel-irqchip",
        "Configure HVF irqchip");
}

static const TypeInfo hvf_accel_type = {
    .name = TYPE_HVF_ACCEL,
    .parent = TYPE_ACCEL,
    .instance_size = sizeof(HVFState),
    .class_init = hvf_accel_class_init,
};

static void hvf_type_init(void)
{
    type_register_static(&hvf_accel_type);
}

type_init(hvf_type_init);

static QemuMutex hvf_host_map_lock;     /* QEMU's own mapping of guest memory: changed by one thread at a time */

/*
 * Jacket: give back to macOS a range of guest memory the guest reported free (virtio-balloon's free page
 * reporting). Advice on the host mapping (MADV_FREE_REUSABLE, MADV_FREE) leaves pages the guest touched where they
 * are: they stay in the guest's own mapping and on the process's footprint (seen 2026-12-01: 15 GB reported, none
 * returned). So the range leaves the guest's mapping, gets fresh memory behind it (which frees the old pages), and
 * is mapped again. The guest does not touch pages while it reports them, so nothing runs into the gap.
 * Returns false when nothing was done (then the caller's ordinary way applies).
 */
bool hvf_discard_range(hwaddr gpa, void *host, size_t size);
bool hvf_discard_range(hwaddr gpa, void *host, size_t size)
{
    static bool refused;
    hv_return_t ret;

    if (!hvf_enabled() || refused) {
        return false;
    }
    QEMU_LOCK_GUARD(&hvf_host_map_lock);
    ret = hv_vm_unmap(gpa, size);
    if (ret != HV_SUCCESS) {
        refused = true;             /* this macOS wants whole mappings: do not try again */
        error_report("hvf: unmapping a part of guest memory to give it back: 0x%x; memory stays with the guest",
                     ret);
        return false;
    }
    if (mmap(host, size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED) {
        error_report("hvf: fresh memory for a range the guest gave back: %s", strerror(errno));
    }
    ret = hv_vm_map(host, gpa, size, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (ret != HV_SUCCESS) {
        error_report("hvf: mapping guest memory at 0x%" HWADDR_PRIx " again: 0x%x", gpa, ret);
        abort();                    /* the guest would find a hole in its memory */
    }
    if (getenv("JACKET_DISCARD_LOG")) {
        static uint64_t calls, bytes;
        calls++;
        bytes += size;
        if (calls == 1 || (bytes >> 30) != ((bytes - size) >> 30)) {
            fprintf(stderr, "given back: %" PRIu64 " ranges, %" PRIu64 " MB\n", calls, bytes >> 20);
        }
    }
    return true;
}

/*
 * Jacket: macOS charges a page of guest memory to QEMU once for every page table that maps it: the guest's own
 * (Apple's hypervisor) and QEMU's, which maps a page once QEMU has read or written it (a virtio disk read, a network
 * buffer). Such a page counts twice in QEMU's footprint, which is what Activity Monitor shows, though it is one page
 * of the Mac's memory; compressed, it counts twice as compressed. Seen 2026-12-09: 4.4 GB of QEMU's 16.8 GB, after
 * 60 GB of disk reads in 3 hours. So every JACKET_HOST_MAP_SWEEP seconds (default 30; 0: never), QEMU's mapping of
 * its anonymous guest memory is replaced, one map entry at a time, by a new mapping of the same memory (a memory
 * entry for it, mapped over it with VM_FLAGS_OVERWRITE). That drops QEMU's page table entries and nothing else: the
 * pages, their contents and the guest's mapping stay. It is atomic, so a QEMU thread touching the memory meanwhile
 * just faults the page in again (and it then counts twice again, until the next sweep).
 */
typedef struct {
    uint8_t *host;
    size_t size;
} HvfHostRange;

static int hvf_sweep_collect(RAMBlock *rb, void *opaque)
{
    GArray *ranges = opaque;
    HvfHostRange r = { qemu_ram_get_host_addr(rb), qemu_ram_get_used_length(rb) };

    /* file-backed blocks (the card's window, shared memory) are other processes' memory too: left alone */
    if (qemu_ram_get_fd(rb) < 0 && !qemu_ram_is_shared(rb) && r.host && r.size) {
        g_array_append_val(ranges, r);
    }
    return 0;
}

/* Maps the memory at [addr, addr + size) over itself; returns how much it did (0: nothing, stop). */
static mach_vm_size_t hvf_remap_over_itself(mach_vm_address_t addr, mach_vm_size_t size, vm_prot_t prot,
                                            vm_inherit_t inherit)
{
    memory_object_size_t esize = size;
    mach_port_t entry = MACH_PORT_NULL;
    mach_vm_address_t at = addr;
    kern_return_t kr;

    kr = mach_make_memory_entry_64(mach_task_self(), &esize, addr, prot, &entry, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS || esize == 0) {
        return 0;
    }
    if (esize > size) {
        esize = size;
    }
    kr = mach_vm_map(mach_task_self(), &at, esize, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, 0, FALSE,
                     prot, prot, inherit);  /* no more than the memory entry carries */
    mach_port_deallocate(mach_task_self(), entry);
    if (kr != KERN_SUCCESS) {
        /* VM_FLAGS_OVERWRITE replaces in one step: on failure the old mapping is still there */
        error_report("hvf: mapping guest memory at %p over itself: 0x%x", (void *)(uintptr_t)addr, kr);
        return 0;
    }
    return esize;
}

static void hvf_sweep_range(uint8_t *start, size_t len, uint64_t *entries)
{
    mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)start;
    mach_vm_address_t end = addr + len;

    while (addr < end) {
        mach_vm_address_t raddr = addr;
        mach_vm_size_t rsize = 0, n;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object_name = MACH_PORT_NULL;

        QEMU_LOCK_GUARD(&hvf_host_map_lock);
        if (mach_vm_region(mach_task_self(), &raddr, &rsize, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info,
                           &count, &object_name) != KERN_SUCCESS || raddr >= end) {
            return;
        }
        if (raddr < addr) {             /* the entry began before: only its part from addr on */
            rsize -= addr - raddr;
            raddr = addr;
        }
        if (raddr + rsize > end) {
            rsize = end - raddr;
        }
        if (info.protection & VM_PROT_READ) {
            n = hvf_remap_over_itself(raddr, rsize, info.protection, info.inheritance);
            if (n) {
                (*entries)++;
                rsize = n;
            }
        }
        addr = raddr + rsize;
    }
}

static uint64_t hvf_footprint(void)
{
    struct rusage_info_v4 ri;

    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&ri)) {
        return 0;
    }
    return ri.ri_phys_footprint;
}

static void *hvf_sweep_thread(void *opaque)
{
    unsigned seconds = GPOINTER_TO_UINT(opaque);
    bool log = getenv("JACKET_DISCARD_LOG");

    rcu_register_thread();
    for (;;) {
        g_autoptr(GArray) ranges = g_array_new(FALSE, FALSE, sizeof(HvfHostRange));
        uint64_t entries = 0, before, t0;

        g_usleep((gulong)seconds * G_USEC_PER_SEC);
        qemu_ram_foreach_block(hvf_sweep_collect, ranges);    /* guest RAM blocks are not removed while running */
        before = hvf_footprint();
        t0 = g_get_monotonic_time();
        for (guint i = 0; i < ranges->len; i++) {
            HvfHostRange *r = &g_array_index(ranges, HvfHostRange, i);
            hvf_sweep_range(r->host, r->size, &entries);
        }
        if (log) {
            fprintf(stderr, "QEMU's mapping of guest memory redone: %" PRIu64 " entries in %" PRIu64
                    " ms, footprint %" PRIu64 " -> %" PRIu64 " MB\n", entries,
                    (uint64_t)(g_get_monotonic_time() - t0) / 1000, before >> 20, hvf_footprint() >> 20);
        }
    }
    return NULL;
}

static void __attribute__((constructor)) hvf_host_map_lock_init(void)
{
    qemu_mutex_init(&hvf_host_map_lock);
}

void hvf_start_host_map_sweep(void)
{
    static QemuThread thread;
    const char *env = getenv("JACKET_HOST_MAP_SWEEP");
    unsigned seconds = env ? (unsigned)atoi(env) : 30;

    if (seconds == 0) {
        return;
    }
    qemu_thread_create(&thread, "hvf-host-map", hvf_sweep_thread, GUINT_TO_POINTER(seconds),
                       QEMU_THREAD_DETACHED);
}
