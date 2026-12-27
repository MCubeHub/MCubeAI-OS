/* User address spaces, LGY/ELF loading and copy_*_user.
 *
 * Every process gets a private low half. The high half (direct map, vmalloc,
 * kernel image) is shared by copying the kernel PML4 entries, so syscalls and
 * interrupts can run on the user CR3 without switching page tables.
 */

#include <mcube/user.h>
#include <mcube/mm.h>
#include <mcube/kernel.h>
#include <mcube/sched.h>
#include <mcube/syscall.h>
#include <mcube/percpu.h>
#include <mcube/io.h>
#include <mcube/lgy.h>
#include <mcube/win32.h>

#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL
#define PML4_INDEX(va) (((va) >> 39) & 0x1FF)
#define PDPT_INDEX(va) (((va) >> 30) & 0x1FF)
#define PD_INDEX(va)   (((va) >> 21) & 0x1FF)
#define PT_INDEX(va)   (((va) >> 12) & 0x1FF)

#define PT_LOAD 1
#define PF_X 1
#define PF_W 2
#define PF_R 4

typedef struct {
    u8  ident[16];
    u16 type;
    u16 machine;
    u32 version;
    u64 entry;
    u64 phoff;
    u64 shoff;
    u32 flags;
    u16 ehsize;
    u16 phentsize;
    u16 phnum;
    u16 shentsize;
    u16 shnum;
    u16 shstrndx;
} Elf64_Ehdr;

typedef struct {
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 paddr;
    u64 filesz;
    u64 memsz;
    u64 align;
} Elf64_Phdr;

extern const u8 user_init_lgy[];
extern const u64 user_init_lgy_size;

static inline u64 *table_ptr(u64 phys) {
    return (u64 *)phys_to_virt(phys);
}

/* Allocate a page-table level with U/S=1 on the link. */
static u64 *user_next_table(u64 *table, u64 index) {
    if (table[index] & PTE_PRESENT) {
        if (table[index] & PTE_HUGE) return NULL;
        return table_ptr(table[index] & PTE_ADDR_MASK);
    }
    u64 phys = pmm_alloc_page();
    if (!phys) return NULL;
    table[index] = phys | PTE_PRESENT | PTE_WRITE | PTE_USER;
    return table_ptr(phys);
}

u64 user_as_create(void) {
    u64 pml4_phys = pmm_alloc_page();
    if (!pml4_phys) return 0;

    u64 *pml4 = table_ptr(pml4_phys);
    u64 *kpml4 = vmm_kernel_pml4();
    for (u32 i = 256; i < 512; i++) pml4[i] = kpml4[i];
    return pml4_phys;
}

int user_map(u64 pml4_phys, u64 va, u64 pa, u64 flags) {
    if (va >= USER_SPACE_END) return -EINVAL;
    u64 *pml4 = table_ptr(pml4_phys);
    u64 *pdpt = user_next_table(pml4, PML4_INDEX(va));
    if (!pdpt) return -ENOMEM;
    u64 *pd = user_next_table(pdpt, PDPT_INDEX(va));
    if (!pd) return -ENOMEM;
    u64 *pt = user_next_table(pd, PD_INDEX(va));
    if (!pt) return -ENOMEM;

    pt[PT_INDEX(va)] = (pa & PTE_ADDR_MASK) | flags | PTE_PRESENT | PTE_USER;
    return 0;
}

void user_as_destroy(u64 pml4_phys) {
    if (!pml4_phys) return;
    u64 *pml4 = table_ptr(pml4_phys);

    for (u32 i = 0; i < 256; i++) {
        if (!(pml4[i] & PTE_PRESENT)) continue;
        u64 *pdpt = table_ptr(pml4[i] & PTE_ADDR_MASK);
        for (u32 j = 0; j < 512; j++) {
            if (!(pdpt[j] & PTE_PRESENT)) continue;
            u64 *pd = table_ptr(pdpt[j] & PTE_ADDR_MASK);
            for (u32 k = 0; k < 512; k++) {
                if (!(pd[k] & PTE_PRESENT)) continue;
                if (pd[k] & PTE_HUGE) continue; /* not used for user mappings */
                u64 *pt = table_ptr(pd[k] & PTE_ADDR_MASK);
                for (u32 l = 0; l < 512; l++) {
                    if (pt[l] & PTE_PRESENT) {
                        if (!(pt[l] & PTE_SHARED)) {
                            pmm_free_page(pt[l] & PTE_ADDR_MASK);
                        }
                    }
                }
                pmm_free_page(pd[k] & PTE_ADDR_MASK); /* PT */
            }
            pmm_free_page(pdpt[j] & PTE_ADDR_MASK);   /* PD */
        }
        pmm_free_page(pml4[i] & PTE_ADDR_MASK);       /* PDPT */
    }
    pmm_free_page(pml4_phys);
}

/* Exported so the PE loader can map .exe sections with exactly the same page
 * flags and zero-fill rules as LGY/ELF segments. */
int user_map_segment(u64 pml4_phys, const u8 *image,
                     u64 vaddr, u64 filesz, u64 memsz,
                     u64 offset, u32 seg_flags) {
    if (memsz == 0) return 0;
    if (vaddr < USER_BASE) return -EINVAL;
    if (vaddr + memsz < vaddr) return -EINVAL;
    if (vaddr + memsz > USER_SPACE_END) return -EINVAL;

    u64 start = ALIGN_DOWN(vaddr, PAGE_SIZE);
    u64 end = ALIGN_UP(vaddr + memsz, PAGE_SIZE);

    for (u64 va = start; va < end; va += PAGE_SIZE) {
        u64 pa = pmm_alloc_page();
        if (!pa) return -ENOMEM;

        u8 *dst = (u8 *)phys_to_virt(pa);
        u64 copy_start = MAX(va, vaddr);
        u64 copy_end = MIN(va + PAGE_SIZE, vaddr + filesz);
        if (copy_end > copy_start) {
            memcpy(dst + (copy_start - va),
                   image + offset + (copy_start - vaddr),
                   copy_end - copy_start);
        }

        u64 flags = 0;
        if (seg_flags & LGY_SEG_W) flags |= PTE_WRITE;
        if (!(seg_flags & LGY_SEG_X)) flags |= PTE_NX;

        if (user_map(pml4_phys, va, pa, flags) != 0) {
            pmm_free_page(pa);
            return -ENOMEM;
        }
    }
    return 0;
}

int user_load_lgy(u64 pml4_phys, const u8 *image, u64 size, u64 *entry_out) {
    if (!lgy_has_magic(image, size)) return -EINVAL;
    if (size < sizeof(lgy_header_t)) return -EINVAL;

    const lgy_header_t *h = (const lgy_header_t *)image;
    if (h->version != LGY_VERSION) return -EINVAL;
    if (h->arch != LGY_ARCH_X86_64) return -EINVAL;
    if (h->kind != LGY_KIND_NATIVE) return -EINVAL;
    if (h->flags != 0 || h->reserved != 0) return -EINVAL;
    if (h->seg_count == 0 || h->seg_count > LGY_MAX_SEGMENTS) return -EINVAL;

    u64 table_size = (u64)h->seg_count * sizeof(lgy_segment_t);
    u64 header_size = sizeof(lgy_header_t) + table_size;
    if (h->header_size != header_size || header_size > size) return -EINVAL;

    if (h->image_size == 0) return -EINVAL;
    if (h->image_base < USER_BASE) return -EINVAL;
    if (h->image_base + h->image_size < h->image_base) return -EINVAL;
    if (h->image_base + h->image_size > USER_SPACE_END) return -EINVAL;

    if (h->crc32 != 0 && lgy_crc32(image + header_size, size - header_size) != h->crc32)
        return -EINVAL;

    const lgy_segment_t *segs = (const lgy_segment_t *)(image + sizeof(*h));
    int entry_ok = 0;

    for (u32 i = 0; i < h->seg_count; i++) {
        const lgy_segment_t *s = &segs[i];
        if (s->memsz == 0 || s->filesz > s->memsz) return -EINVAL;
        if (s->offset < header_size) return -EINVAL;
        if (s->offset + s->filesz < s->offset || s->offset + s->filesz > size)
            return -EINVAL;
        if (s->flags & ~(LGY_SEG_X | LGY_SEG_W | LGY_SEG_R)) return -EINVAL;
        if (s->align && (s->align & (s->align - 1))) return -EINVAL;

        if (h->entry >= s->vaddr && h->entry < s->vaddr + s->memsz &&
            (s->flags & LGY_SEG_X)) {
            entry_ok = 1;
        }

        int rc = user_map_segment(pml4_phys, image, s->vaddr, s->filesz,
                                  s->memsz, s->offset, s->flags);
        if (rc != 0) return rc;
    }

    if (!entry_ok) return -EINVAL;
    *entry_out = h->entry;
    return 0;
}

int user_load_elf(u64 pml4_phys, const u8 *image, u64 size, u64 *entry_out) {
    if (size < sizeof(Elf64_Ehdr)) return -EINVAL;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)image;

    if (eh->ident[0] != 0x7F || eh->ident[1] != 'E' ||
        eh->ident[2] != 'L' || eh->ident[3] != 'F') {
        return -EINVAL;
    }
    if (eh->ident[4] != 2 /* ELFCLASS64 */ || eh->machine != 62 /* EM_X86_64 */) {
        return -EINVAL;
    }
    if (eh->phentsize != sizeof(Elf64_Phdr) || eh->phnum == 0) return -EINVAL;
    if (eh->phoff + (u64)eh->phnum * eh->phentsize > size) return -EINVAL;

    for (u16 i = 0; i < eh->phnum; i++) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(image + eh->phoff +
                                                    (u64)i * eh->phentsize);
        if (ph->type != PT_LOAD || ph->memsz == 0) continue;
        if (ph->offset + ph->filesz > size) return -EINVAL;

        /* ELF PF_X/PF_W/PF_R share the LGY_SEG_* bit values. */
        int rc = user_map_segment(pml4_phys, image, ph->vaddr, ph->filesz,
                                  ph->memsz, ph->offset, ph->flags);
        if (rc != 0) return rc;
    }

    *entry_out = eh->entry;
    return 0;
}

/* ---- copy_*_user --------------------------------------------------- */

static int user_range_ok(u64 va, u64 n, int write) {
    if (n == 0) return 1;
    if (va + n < va) return 0;
    if (va < USER_BASE || va + n > USER_SPACE_END) return 0;

    task_t *t = current_task();
    u64 pml4 = (t && t->pml4_phys) ? t->pml4_phys : vmm_kernel_pml4_phys();

    u64 first = ALIGN_DOWN(va, PAGE_SIZE);
    u64 last = ALIGN_UP(va + n, PAGE_SIZE);
    for (u64 p = first; p < last; p += PAGE_SIZE) {
        u64 pte = vmm_query_in(pml4, p);
        if (!pte || !(pte & PTE_USER)) return 0;
        if (write && !(pte & PTE_WRITE)) return 0;
    }
    return 1;
}

int copy_from_user(void *dst, const void *usrc, u64 n) {
    if (!user_range_ok((u64)(uptr)usrc, n, 0)) return -EFAULT;
    memcpy(dst, usrc, n);
    return 0;
}

int copy_to_user(void *udst, const void *src, u64 n) {
    if (!user_range_ok((u64)(uptr)udst, n, 1)) return -EFAULT;
    memcpy(udst, src, n);
    return 0;
}

/* ---- address-space cloning (fork) ---------------------------------- */

static int clone_table(u64 *src, u64 *dst, int level) {
    for (u32 i = 0; i < 512; i++) {
        u64 e = src[i];
        if (!(e & PTE_PRESENT)) continue;

        u64 phys = e & PTE_ADDR_MASK;
        if (level == 1) {
            if (e & PTE_HUGE) return -EINVAL;
            if (e & PTE_SHARED) {
                /* Device/shared mapping (framebuffer): both address spaces
                 * point at the same physical range; neither owns it. */
                dst[i] = e;
                continue;
            }
            u64 pa = pmm_alloc_page();
            if (!pa) return -ENOMEM;
            memcpy(phys_to_virt(pa), phys_to_virt(phys), PAGE_SIZE);
            dst[i] = pa | (e & ~PTE_ADDR_MASK);
            continue;
        }

        u64 child = pmm_alloc_page();
        if (!child) return -ENOMEM;
        memset(phys_to_virt(child), 0, PAGE_SIZE);
        dst[i] = child | (e & ~PTE_ADDR_MASK);
        int rc = clone_table(table_ptr(phys), table_ptr(child), level - 1);
        if (rc != 0) return rc;
    }
    return 0;
}

u64 user_as_clone(u64 src_pml4_phys) {
    if (!src_pml4_phys) return 0;

    u64 pml4_phys = user_as_create();
    if (!pml4_phys) return 0;

    u64 *src = table_ptr(src_pml4_phys);
    u64 *dst = table_ptr(pml4_phys);
    for (u32 i = 0; i < 256; i++) {
        if (!(src[i] & PTE_PRESENT)) continue;
        if (src[i] & PTE_HUGE) {
            user_as_destroy(pml4_phys);
            return 0;
        }
        u64 child = pmm_alloc_page();
        if (!child) {
            user_as_destroy(pml4_phys);
            return 0;
        }
        memset(phys_to_virt(child), 0, PAGE_SIZE);
        dst[i] = child | (src[i] & ~PTE_ADDR_MASK);
        if (clone_table(table_ptr(src[i] & PTE_ADDR_MASK),
                        table_ptr(child), 3) != 0) {
            user_as_destroy(pml4_phys);
            return 0;
        }
    }
    return pml4_phys;
}

/* ---- exec: build a fresh image + argument stack --------------------- */

#define EXEC_MAX_ARGS 32
#define EXEC_MAX_ENVS 32

typedef struct exec_stack {
    u64 base;
    u64 pages[USER_STACK_PAGES];
    u64 top;
} exec_stack_t;

static u8 *stack_ptr(exec_stack_t *s, u64 va) {
    u64 off = va - s->base;
    u64 page = off / PAGE_SIZE;
    if (page >= USER_STACK_PAGES) return NULL;
    return (u8 *)phys_to_virt(s->pages[page]) + (off % PAGE_SIZE);
}

static int stack_write(exec_stack_t *s, u64 va, const void *src, u64 len) {
    const u8 *p = (const u8 *)src;
    while (len) {
        u64 chunk = PAGE_SIZE - (va % PAGE_SIZE);
        if (chunk > len) chunk = len;
        u8 *dst = stack_ptr(s, va);
        if (!dst) return -EFAULT;
        memcpy(dst, p, chunk);
        va += chunk;
        p += chunk;
        len -= chunk;
    }
    return 0;
}

static int stack_push_string(exec_stack_t *s, u64 *sp, const char *str, u64 *out) {
    u64 len = strlen(str) + 1;
    if (*sp < s->base + len) return -ENOMEM;
    *sp -= len;
    if (stack_write(s, *sp, str, len) != 0) return -EFAULT;
    *out = *sp;
    return 0;
}

static int stack_push_u64(exec_stack_t *s, u64 *sp, u64 value) {
    if (*sp < s->base + sizeof(value)) return -ENOMEM;
    *sp -= sizeof(value);
    return stack_write(s, *sp, &value, sizeof(value));
}

int user_exec(const u8 *image, u64 size, char *const argv[], char *const envp[],
              u64 *entry_out, u64 *rsp_out, u64 *pml4_out) {
    u64 pml4 = user_as_create();
    if (!pml4) return -ENOMEM;

    u64 entry = 0;
    int is_pe = user_pe_detect(image, size);
    int rc;
    if (is_pe) {
        u64 base = 0;
        rc = user_load_pe(pml4, image, size, &entry, &base);
    } else if (lgy_has_magic(image, size)) {
        rc = user_load_lgy(pml4, image, size, &entry);
    } else {
        rc = user_load_elf(pml4, image, size, &entry);
    }
    if (rc != 0) {
        user_as_destroy(pml4);
        return rc;
    }

    exec_stack_t st;
    st.base = USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE;
    st.top = USER_STACK_TOP;
    for (u64 i = 0; i < USER_STACK_PAGES; i++) {
        u64 pa = pmm_alloc_page();
        if (!pa) {
            user_as_destroy(pml4);
            return -ENOMEM;
        }
        st.pages[i] = pa;
        if (user_map(pml4, st.base + i * PAGE_SIZE, pa, PTE_WRITE | PTE_NX) != 0) {
            pmm_free_page(pa);
            user_as_destroy(pml4);
            return -ENOMEM;
        }
    }

    u64 argp[EXEC_MAX_ARGS];
    u64 envp_addr[EXEC_MAX_ENVS];
    int argc = 0, envc = 0;

    if (is_pe) {
        /* A PE entry point is an ordinary function: it expects a return
         * address on the stack and 16-byte alignment, not an argv block. The
         * command line is delivered through the Win32 bridge instead. */
        u64 sp = ALIGN_DOWN(USER_STACK_TOP - 0x100, 16);
        if (stack_push_u64(&st, &sp, 0) != 0) goto fail;
        *entry_out = entry;
        *rsp_out = sp;
        *pml4_out = pml4;
        return 0;
    }

    while (argv && argv[argc] && argc < EXEC_MAX_ARGS) argc++;
    while (envp && envp[envc] && envc < EXEC_MAX_ENVS) envc++;

    u64 sp = st.top;
    for (int i = envc - 1; i >= 0; i--) {
        if (stack_push_string(&st, &sp, envp[i], &envp_addr[i]) != 0) {
            user_as_destroy(pml4);
            return -ENOMEM;
        }
    }
    for (int i = argc - 1; i >= 0; i--) {
        if (stack_push_string(&st, &sp, argv[i], &argp[i]) != 0) {
            user_as_destroy(pml4);
            return -ENOMEM;
        }
    }

    sp = ALIGN_DOWN(sp, 16);
    if (stack_push_u64(&st, &sp, 0) != 0) goto fail;          /* envp NULL */
    for (int i = envc - 1; i >= 0; i--) {
        if (stack_push_u64(&st, &sp, envp_addr[i]) != 0) goto fail;
    }
    if (stack_push_u64(&st, &sp, 0) != 0) goto fail;          /* argv NULL */
    for (int i = argc - 1; i >= 0; i--) {
        if (stack_push_u64(&st, &sp, argp[i]) != 0) goto fail;
    }
    if (stack_push_u64(&st, &sp, (u64)argc) != 0) goto fail;

    *entry_out = entry;
    *rsp_out = sp;
    *pml4_out = pml4;
    return 0;

fail:
    user_as_destroy(pml4);
    return -ENOMEM;
}

/* ---- program break (brk) ------------------------------------------- */

#define USER_HEAP_BASE 0x0000000001000000ULL   /* 16 MiB */
#define USER_HEAP_LIMIT 0x0000000010000000ULL  /* grow up to 256 MiB */

u64 user_brk_default(void) { return USER_HEAP_BASE; }

int user_brk_set(u64 pml4_phys, u64 *brk, u64 *brk_end, u64 addr) {
    if (addr < USER_HEAP_BASE || addr > USER_HEAP_LIMIT) return -ENOMEM;
    if (addr > *brk_end) {
        u64 start = ALIGN_UP(*brk_end, PAGE_SIZE);
        u64 end = ALIGN_UP(addr, PAGE_SIZE);
        for (u64 va = start; va < end; va += PAGE_SIZE) {
            u64 pa = pmm_alloc_page();
            if (!pa) return -ENOMEM;
            if (user_map(pml4_phys, va, pa, PTE_WRITE | PTE_NX) != 0) {
                pmm_free_page(pa);
                return -ENOMEM;
            }
        }
        *brk_end = end;
    }
    *brk = addr;
    return 0;
}

/* ---- init ---------------------------------------------------------- */

int user_spawn_init(void) {
    static char *argv[] = { "init", NULL };
    static char *envp[] = { "PATH=/bin", "HOME=/", "USER=root", NULL };

    u64 pml4 = 0, entry = 0, rsp = 0;
    int rc = user_exec(user_init_lgy, user_init_lgy_size, argv, envp,
                       &entry, &rsp, &pml4);
    if (rc != 0) {
        kprintf("[user] cannot load init LGY (%d)\n", rc);
        return rc;
    }

    task_t *t = task_create_user("init", entry, rsp, pml4);
    if (!t) {
        user_as_destroy(pml4);
        return -ENOMEM;
    }
    t->brk = user_brk_default();
    t->brk_end = user_brk_default();

    kprintf("[user] init: %u-byte LGY, entry %p, stack %p, pml4 %p, pid %u\n",
            (u32)user_init_lgy_size, (void *)entry, (void *)rsp,
            (void *)pml4, t->pid);
    return 0;
}
