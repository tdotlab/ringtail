// Memory management: kernel heap, physical frames, address spaces,
// and checked access to user memory.
#ifndef RINGTAIL_MM_H
#define RINGTAIL_MM_H

#include <stdint.h>
#include <stddef.h>
#include "ringtail/abi.h"  // SHM_BASE

#define PAGE_SIZE 4096u

// ---- Kernel heap (heap.c) ----
// First-fit allocator with coalescing. Safe to call with interrupts
// on or off, but not from an interrupt handler that interrupted the
// heap itself (it disables interrupts internally, so that cannot
// happen).
void heap_init(void* start, size_t size);
void* kmalloc(size_t size);
void* kzalloc(size_t size);
// Returns 0, -1 for a pointer that is not a heap block, -2 for a
// block that is already free.
int kfree(void* p);

typedef struct {
    uintptr_t start;
    uint32_t total, used, free, free_blocks, largest_free;
} heap_stats_t;
void heap_get_stats(heap_stats_t* s);

// ---- Physical memory as the kernel sees it ----
// The kernel lives in the top half of every address space (the layout
// is under Paging below). It reaches RAM through the direct map, a
// mapping of all of physical memory at DIRECT_MAP, and its own image
// through the mapping at KERNEL_VMA it is linked for. Every place that
// turns a physical address into a pointer, or a pointer into an
// address a device will use, goes through these two.
#define KERNEL_VMA      0xFFFFFFFF80000000ull
#define DIRECT_MAP      0xFFFF800000000000ull
// One PML4 entry's worth; RAM above this is left unused.
#define DIRECT_MAP_SIZE (512ull << 30)
// What the boot page tables map at DIRECT_MAP, until paging_init has
// mapped the rest.
#define BOOT_MAP_LIMIT  0x100000000ull

static inline void* phys_to_virt(uintptr_t phys) { return (void*)(phys + DIRECT_MAP); }
// For a pointer into the direct map or into the kernel image.
static inline uintptr_t virt_to_phys(const void* p) {
    uintptr_t v = (uintptr_t)p;
    return v >= KERNEL_VMA ? v - KERNEL_VMA : v - DIRECT_MAP;
}

// ---- Physical frames (frame.c) ----
// Hand every usable frame above 1 MB and below limit to the allocator,
// except the kernel image and everything up to reserved_end (the
// heap). Until frames_mapped is called, frames come from the bottom of
// RAM, which the boot page tables reach; after it, from the top.
void frames_init(uintptr_t reserved_end, uintptr_t limit);
// The direct map now covers every frame (paging_init has run).
void frames_mapped(void);
// Returns a zeroed 4 KB frame, or 0 when memory is exhausted.
uintptr_t frame_alloc(void);
void frame_free(uintptr_t phys);
void frame_stats(uint32_t* total, uint32_t* free);

// ---- Paging (arch/<arch>/paging.c) ----
// Layout of every address space (48-bit virtual addresses, so the
// lower half ends at 128 TB and the upper half starts at -128 TB):
//   0 - 1 GB       not mapped, so null pointers, and physical
//                  addresses used as pointers, fault
//   1 GB - 3 GB    user: program image and heap below 2 GB, shared
//                  memory from 2 GB, then a 1 MB stack region just
//                  below 3 GB that grows on demand
//   the rest of the lower half   not mapped
//   DIRECT_MAP     all RAM, and the first 4 MB whatever is there:
//                  kernel only, never executable, the kernel image's
//                  text and read-only data read-only here too
//   KERNEL_VMA + 1 MB   the kernel image (-2 GB): text executable and
//                  read-only, read-only data, then data and .bss
//   MMIO_WINDOW    device registers and the framebuffer (mmio_map,
//                  -1 GB): kernel only, uncached or write-combining
// The upper half is the same in every address space (as_create copies
// its PML4 entries, and the tables under them never change places).
#define USER_BASE        0x40000000u
#define USER_TOP         0xC0000000u
#define USER_STACK_TOP   USER_TOP
#define USER_STACK_MAX   (1024u * 1024u)
#define USER_STACK_LOW   (USER_STACK_TOP - USER_STACK_MAX)
// Program images and the heap end below the shared memory region
// (SHM_BASE, 2 GB, abi.h), which ends a page below the lowest possible
// stack page, so a guard gap that is never mapped is left there.
#define USER_IMAGE_LIMIT SHM_BASE
#define USER_SHM_TOP     (USER_STACK_LOW - PAGE_SIZE)

// A page table entry is as wide as a pointer.
typedef uintptr_t pte_t;
#define PTE_PRESENT  0x001
#define PTE_WRITE    0x002
#define PTE_USER     0x004
#define PTE_PS       0x080
#define PTE_GLOBAL   0x100

// Builds the kernel's tables, with the direct map up to ram_top, and
// switches to them.
void paging_init(uintptr_t ram_top);
uintptr_t kernel_pd(void);
// Whether va is mapped in the kernel's half, for code that must not
// fault (the panic backtrace).
int kernel_mapped(uintptr_t va);

// Device memory. Kernel only, mapped at boot before any program starts
// (the window's page tables are shared by every address space).
// Returns the virtual address of phys, or 0 when the window
// (MMIO_WINDOW_SIZE in all, room for a framebuffer of 1920x1200 at 32
// bits and the registers) is full. mmio_map is uncached, for
// registers; mmio_map_wc is write-combining, for a framebuffer.
#define MMIO_WINDOW      0xFFFFFFFFC0000000ull
#define MMIO_WINDOW_SIZE 0x02000000u
void* mmio_map(uintptr_t phys, uint32_t size);
void* mmio_map_wc(uintptr_t phys, uint32_t size);

// An address space is named by the physical address of its top-level
// table (the PML4): what goes in CR3.
uintptr_t as_create(void);
void as_destroy(uintptr_t pd);
// Map a fresh zeroed frame at va (page aligned, user range). If the
// page is already mapped, it is kept and its write permission is
// widened when writable is set. Returns the frame or 0 when out of
// memory.
uintptr_t as_map(uintptr_t pd, uintptr_t va, int writable);
// A copy of the user half, for fork: private pages copied, shared
// memory pages mapped to the same frames. 0 when out of memory.
uintptr_t as_clone(uintptr_t pd);
// Frame backing va, or 0 when it is not mapped.
uintptr_t as_lookup(uintptr_t pd, uintptr_t va, int* writable);
// Count of user pages mapped, for the task list.
uint32_t as_pages(uintptr_t pd);
// Shared memory: frames that belong to a shared memory object, not to
// the address space. as_share maps frame at va (which must be free);
// as_unshare takes the mapping away again. as_destroy leaves the
// frames of such pages alone. -ENOMEM if a page table could not be
// made, -EEXIST if va is in use.
int as_share(uintptr_t pd, uintptr_t va, uintptr_t frame);
void as_unshare(uintptr_t pd, uintptr_t va);

// ---- Shared memory objects (shm.c), SYS_SHM_* in abi.h ----
struct task;
long shm_new(uint32_t size, shm_info_t* info);   // for the current task
long shm_map(uint32_t id, shm_info_t* info);
long shm_unmap(uintptr_t addr);
void shm_task_fork(struct task* child, const struct task* parent);  // the same mappings, counted
void shm_task_exit(struct task* t);  // lets go of everything t has mapped

// Called for a page fault taken in user mode. Returns 1 if the
// fault was a stack access that has now been satisfied by growing
// the stack, 0 if the program must be killed.
int user_fault_fixup(uintptr_t addr, uintptr_t err);

// ---- Checked user access (usermem.c) ----
// These validate against the current task's page tables: every byte
// must be in the user range, mapped, user accessible, and writable
// for writes. They return 0 or -EFAULT. Nothing is copied unless the
// whole range is valid.
int user_range_ok(uintptr_t uaddr, size_t len, int write);
int copy_from_user(void* dst, const void* usrc, size_t len);
int copy_to_user(void* udst, const void* src, size_t len);
// Copy a NUL-terminated string of at most max-1 characters. Returns
// its length, -EFAULT, or -ENAMETOOLONG when it does not fit.
int strncpy_from_user(char* dst, const char* usrc, size_t max);

#endif
