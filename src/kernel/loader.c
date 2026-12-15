// Program loader: reads a static 64-bit x86_64 ELF executable from
// the disk into a fresh address space and starts it as a user task,
// or (loader_exec) puts it in place of the current task's program.
//
// The file is untrusted. Every header field is checked before use,
// segments must lie inside the user image range, and file offsets
// must lie inside the file. Anything else is -ENOEXEC.
//
// The program break starts at the first page after the image, so the
// heap grows up from there toward the stack's guard gap.
//
// Initial user stack, from the top down: the argument strings, the
// argv array (NULL terminated), then argc and argv in pointer-sized
// words, 16-byte aligned, below them a zero return address, so the
// stack is as if _start(argc, argv) had just been called.
#include "kernel.h"
#include "task.h"
#include "fs.h"
#include "mm.h"
#include "lib.h"
#include "ringtail/abi.h"

#define ET_EXEC 2
#define PT_LOAD 1
#define PF_W 2
#define MAX_PHDRS 16
#define ARGS_MAX_BYTES 3072

#define ELF_CLASS 2     // 64-bit
#define ELF_MACHINE 62  // EM_X86_64
typedef struct {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} elf_header_t;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} elf_phdr_t;

static int read_exact(int node, void* buf, uint32_t len, uint32_t off) {
    int n = diskfs_pread(node, buf, len, off);
    if (n < 0) return n;
    return (uint32_t)n == len ? 0 : -ENOEXEC;
}

static int load_segment(int node, uintptr_t pd, const elf_phdr_t* ph, uint32_t file_size) {
    if (ph->filesz > ph->memsz) return -ENOEXEC;
    if (ph->offset > file_size || ph->filesz > file_size - ph->offset) return -ENOEXEC;
    if (ph->vaddr < USER_BASE || ph->vaddr >= USER_IMAGE_LIMIT) return -ENOEXEC;
    if (ph->memsz > USER_IMAGE_LIMIT - ph->vaddr) return -ENOEXEC;

    // Every value is now inside the user image range or the file.
    uintptr_t vaddr = (uintptr_t)ph->vaddr;
    uintptr_t file_end = vaddr + (uintptr_t)ph->filesz;
    uintptr_t mem_end = vaddr + (uintptr_t)ph->memsz;
    uint32_t offset = (uint32_t)ph->offset;
    for (uintptr_t va = ALIGN_DOWN(vaddr, PAGE_SIZE); va < mem_end; va += PAGE_SIZE) {
        uintptr_t frame = as_map(pd, va, (ph->flags & PF_W) != 0);
        if (!frame) return -ENOMEM;
        // Frames come zeroed, which takes care of .bss. Copy the part
        // of the file that lands in this page, through the kernel's
        // mapping of the frame.
        uintptr_t lo = MAX(va, vaddr);
        uintptr_t hi = MIN(va + PAGE_SIZE, file_end);
        if (lo < hi) {
            int r = read_exact(node, (uint8_t*)phys_to_virt(frame) + (lo - va), (uint32_t)(hi - lo),
                               offset + (uint32_t)(lo - vaddr));
            if (r) return r;
        }
    }
    return 0;
}

static int load_image(int node, uintptr_t pd, uintptr_t* entry, uintptr_t* end) {
    elf_header_t h;
    uint32_t size = diskfs_size(node);
    int r = read_exact(node, &h, sizeof h, 0);
    if (r) return r;
    if (h.ident[0] != 0x7F || h.ident[1] != 'E' || h.ident[2] != 'L' || h.ident[3] != 'F') return -ENOEXEC;
    if (h.ident[4] != ELF_CLASS || h.ident[5] != 1) return -ENOEXEC;  // our width, little endian
    if (h.type != ET_EXEC || h.machine != ELF_MACHINE || h.version != 1) return -ENOEXEC;
    if (h.phentsize != sizeof(elf_phdr_t) || h.phnum == 0 || h.phnum > MAX_PHDRS) return -ENOEXEC;
    if (h.entry < USER_BASE || h.entry >= USER_IMAGE_LIMIT) return -ENOEXEC;

    elf_phdr_t ph[MAX_PHDRS];
    if (h.phoff > size) return -ENOEXEC;
    r = read_exact(node, ph, h.phnum * (uint32_t)sizeof(elf_phdr_t), (uint32_t)h.phoff);
    if (r) return r;
    int loaded = 0;
    uintptr_t top = 0;
    for (int i = 0; i < h.phnum; i++) {
        if (ph[i].type != PT_LOAD || ph[i].memsz == 0) continue;
        r = load_segment(node, pd, &ph[i], size);
        if (r) return r;
        loaded++;
        if (ph[i].vaddr + ph[i].memsz > top) top = (uintptr_t)(ph[i].vaddr + ph[i].memsz);
    }
    if (!loaded) return -ENOEXEC;
    *entry = (uintptr_t)h.entry;
    *end = ALIGN_UP(top, PAGE_SIZE);
    return 0;
}

// The stack a program starts with, built in its top two pages: the
// argument and environment strings, the NULL-terminated envp and argv
// arrays, then argc, argv and envp as if _start(argc, argv, envp) had
// just been called, with a zero return address. envp may be NULL.
#define START_PAGES 2
static int setup_stack(uintptr_t pd, int argc, const char* const* argv, const char* const* envp, uintptr_t* sp_out) {
    int envc = 0;
    while (envp && envp[envc]) {
        if (envc == ENV_MAX) return -E2BIG;
        envc++;
    }
    const uint32_t size = START_PAGES * PAGE_SIZE;
    const uint32_t word = sizeof(uintptr_t);
    uintptr_t base = USER_STACK_TOP - size;
    uint8_t* img = kmalloc(size);
    if (!img) return -ENOMEM;
    memset(img, 0, size);
    uint32_t sp = size;  // offset into img
    uint32_t used = 0;
    uintptr_t uenv[ENV_MAX + 1];
    uintptr_t uargv[ARGV_MAX + 1];
    int r = 0;
    for (int i = envc - 1; i >= 0; i--) {
        uint32_t len = strlen(envp[i]) + 1;
        if ((used += len) > ENV_MAX_BYTES) { r = -E2BIG; goto out; }
        sp -= len;
        memcpy(img + sp, envp[i], len);
        uenv[i] = base + sp;
    }
    used = 0;
    for (int i = argc - 1; i >= 0; i--) {
        uint32_t len = strlen(argv[i]) + 1;
        if ((used += len) > ARGS_MAX_BYTES) { r = -E2BIG; goto out; }
        sp -= len;
        memcpy(img + sp, argv[i], len);
        uargv[i] = base + sp;
    }
    uenv[envc] = 0;
    uargv[argc] = 0;
    sp = ALIGN_DOWN(sp, word) - (uint32_t)(envc + 1) * word;
    memcpy(img + sp, uenv, (uint32_t)(envc + 1) * word);
    uintptr_t envp_addr = base + sp;
    sp -= (uint32_t)(argc + 1) * word;
    memcpy(img + sp, uargv, (uint32_t)(argc + 1) * word);
    uintptr_t argv_addr = base + sp;

    uint32_t a = ALIGN_DOWN(sp - 3 * word, 16);  // where argc goes
    uintptr_t* w = (uintptr_t*)(img + a);
    w[0] = (uintptr_t)argc;
    w[1] = argv_addr;
    w[2] = envp_addr;
    w[-1] = 0;  // return address: _start never returns
    *sp_out = base + a - word;
    for (uint32_t off = 0; off < size; off += PAGE_SIZE) {
        uintptr_t frame = as_map(pd, base + off, 1);
        if (!frame) { r = -ENOMEM; goto out; }
        memcpy(phys_to_virt(frame), img + off, PAGE_SIZE);
    }
out:
    kfree(img);
    return r;
}

int loader_spawn(int at, const char* path, int argc, const char* const* argv, const char* const* envp,
                 int job, const int std[SPAWN_FDS], int held, unsigned sigign) {
    if (argc < 1 || argc > ARGV_MAX) return -E2BIG;
    int node = diskfs_lookup(at, path);  // referenced, so nobody deletes it while we read it
    if (node < 0) return node;

    int r;
    uintptr_t entry = 0, sp = 0, end = 0;
    uintptr_t pd = as_create();
    if (!pd) { r = -ENOMEM; goto out; }
    r = load_image(node, pd, &entry, &end);
    if (!r) r = setup_stack(pd, argc, argv, envp, &sp);
    if (r) { as_destroy(pd); goto out; }
    r = task_create_user(argv[0], pd, entry, sp, end, job, std, held, sigign);  // owns pd from here
out:
    diskfs_unref(node);
    return r;
}

// The current task becomes the program at path (SYS_EXEC). The new
// image is built first, so an error leaves the caller as it was.
int loader_exec(int at, const char* path, int argc, const char* const* argv, const char* const* envp, struct regs* regs) {
    if (argc < 1 || argc > ARGV_MAX) return -E2BIG;
    int node = diskfs_lookup(at, path);
    if (node < 0) return node;
    uintptr_t entry = 0, sp = 0, end = 0;
    uintptr_t pd = as_create();
    int r = pd ? load_image(node, pd, &entry, &end) : -ENOMEM;
    if (!r) r = setup_stack(pd, argc, argv, envp, &sp);
    diskfs_unref(node);
    if (r) {
        if (pd) as_destroy(pd);
        return r;
    }
    task_exec(argv[0], pd, entry, sp, end, regs);
    return 0;
}
