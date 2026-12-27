/* PE/COFF (.exe) loading.
 *
 * Windows binaries are mapped exactly like native programs: every section
 * becomes a user page range with the flags its characteristics ask for. The
 * one Windows-specific step is the import table: each thunk that points at
 * kernel32.dll is rewritten to the address of a tiny trampoline in the bridge
 * page (see <mcube/win32.h>), so the imported function calls a syscall instead
 * of a DLL.
 *
 * Images are loaded at their preferred base. A .exe whose base collides with
 * something already mapped is rejected rather than relocated: moving a PE
 * requires applying every DIR64 fixup, and every binary the shell ships is
 * linked at a free base.
 */

#include <mcube/win32.h>
#include <mcube/user.h>
#include <mcube/mm.h>
#include <mcube/kernel.h>
#include <mcube/lgy.h>

#define PE_DOS_MAGIC      0x5A4Du       /* "MZ" */
#define PE_NT_SIG         0x00004550u   /* "PE\0\0" */
#define PE_MACHINE_AMD64  0x8664
#define PE_OPT_MAGIC_PLUS 0x20Bu
#define PE_MAX_SECTIONS   24
#define PE_DIR_IMPORT     1
#define PE_IMPORT_MAX     240

#define PE_SCN_EXEC       0x20000000u
#define PE_SCN_READ       0x40000000u
#define PE_SCN_WRITE      0x80000000u

#define PTE_ADDR 0x000FFFFFFFFFF000ULL

typedef struct PACKED pe_dos {
    u16 magic;
    u8  pad[58];
    u32 lfanew;
} pe_dos_t;

typedef struct PACKED pe_coff {
    u32 sig;
    u16 machine;
    u16 nsec;
    u32 timestamp;
    u32 symptr;
    u32 nsym;
    u16 optsz;
    u16 chars;
} pe_coff_t;

typedef struct PACKED pe_opt64 {
    u16 magic;
    u8  link_major, link_minor;
    u32 code_size, init_size, uninit_size;
    u32 entry;
    u32 code_base;
    u64 image_base;
    u32 sect_align, file_align;
    u16 os_major, os_minor, img_major, img_minor, sub_major, sub_minor;
    u32 win32_ver;
    u32 image_size;
    u32 header_size;
    u32 checksum;
    u16 subsystem, dll_chars;
    u64 stack_reserve, stack_commit, heap_reserve, heap_commit;
    u32 loader_flags;
    u32 ndirs;
} pe_opt64_t;

typedef struct PACKED pe_section {
    char name[8];
    u32 vsize, vaddr, rsize, roff;
    u32 relptr, lineptr;
    u16 nrel, nline;
    u32 chars;
} pe_section_t;

typedef struct PACKED pe_import {
    u32 oft, name, ft, stamp;
} pe_import_t;

typedef struct {
    const char *name;
    u8 api;
} pe_known_t;

/* Everything the bridge can service. Names are matched case-sensitively, the
 * way the loader matches exported symbols. */
static const pe_known_t g_known[] = {
    { "GetStdHandle",         WIN32_GET_STD_HANDLE },
    { "WriteFile",            WIN32_WRITE_FILE },
    { "WriteConsoleA",        WIN32_WRITE_CONSOLE_A },
    { "ExitProcess",          WIN32_EXIT_PROCESS },
    { "Sleep",                WIN32_SLEEP },
    { "GetLastError",         WIN32_GET_LAST_ERROR },
    { "SetLastError",         WIN32_SET_LAST_ERROR },
    { "GetCommandLineA",      WIN32_GET_COMMAND_LINE_A },
    { "GetModuleHandleA",     WIN32_GET_MODULE_HANDLE_A },
    { "VirtualAlloc",         WIN32_VIRTUAL_ALLOC },
    { "VirtualFree",          WIN32_VIRTUAL_FREE },
    { "HeapAlloc",            WIN32_HEAP_ALLOC },
    { "HeapFree",             WIN32_HEAP_FREE },
    { "GetProcessHeap",       WIN32_GET_PROCESS_HEAP },
    { "GetTickCount",         WIN32_GET_TICK_COUNT },
    { "GetTickCount64",       WIN32_GET_TICK_COUNT },
    { "GetCurrentProcessId",  WIN32_GET_CURRENT_PROCESS_ID },
    { "IsDebuggerPresent",    WIN32_IS_DEBUGGER_PRESENT },
};

static int pe_lookup(const char *name) {
    for (usize i = 0; i < sizeof(g_known) / sizeof(g_known[0]); i++) {
        if (strcmp(g_known[i].name, name) == 0) return g_known[i].api;
    }
    return -1;
}

int user_pe_detect(const u8 *image, u64 size) {
    if (!image || size < sizeof(pe_dos_t)) return 0;
    const pe_dos_t *dos = (const pe_dos_t *)image;
    if (dos->magic != PE_DOS_MAGIC) return 0;
    if ((u64)dos->lfanew + sizeof(pe_coff_t) > size) return 0;
    const pe_coff_t *coff = (const pe_coff_t *)(image + dos->lfanew);
    return coff->sig == PE_NT_SIG;
}

/* RVA -> pointer inside the file image. Section table lookup, with the header
 * region handled first because some binaries keep small data there. */
static const u8 *pe_rva(const u8 *image, u64 size, u32 header_size,
                        const pe_section_t *secs, u16 nsec, u32 rva) {
    u64 off;
    if (rva < header_size) {
        off = rva;
    } else {
        const pe_section_t *hit = NULL;
        for (u16 i = 0; i < nsec; i++) {
            u32 span = secs[i].vsize ? secs[i].vsize : secs[i].rsize;
            if (rva >= secs[i].vaddr && rva < secs[i].vaddr + span) {
                hit = &secs[i];
                break;
            }
        }
        if (!hit) return NULL;
        off = (u64)hit->roff + (rva - hit->vaddr);
    }
    if (off >= size) return NULL;
    return image + off;
}

/* Write into an already-mapped user page range through the direct map. The
 * kernel currently runs on its own CR3 while loading, so the target virtual
 * address cannot be dereferenced directly. */
static int pe_poke(u64 pml4, u64 va, const void *src, u64 len) {
    const u8 *p = (const u8 *)src;
    while (len) {
        u64 page = va & ~(PAGE_SIZE - 1);
        u64 off = va - page;
        u64 chunk = PAGE_SIZE - off;
        if (chunk > len) chunk = len;

        u64 pte = vmm_query_in(pml4, page);
        if (!pte || !(pte & PTE_PRESENT)) return -EFAULT;
        memcpy((u8 *)phys_to_virt(pte & PTE_ADDR) + off, p, chunk);

        va += chunk;
        p += chunk;
        len -= chunk;
    }
    return 0;
}

/* 16 bytes: mov r10,rcx / mov eax,id / syscall / ret, or a null stub. */
static void pe_thunk(u8 *page, u32 slot, int api) {
    u8 *t = page + WIN32_SHIM_THUNKS + (u64)slot * 16;
    if (api < 0) {
        t[0] = 0x31;    /* xor eax, eax */
        t[1] = 0xC0;
        t[2] = 0xC3;    /* ret */
        return;
    }
    u32 id = SYS_WIN32_BASE + (u32)api;
    t[0] = 0x49; t[1] = 0x89; t[2] = 0xCA;   /* mov r10, rcx */
    t[3] = 0xB8;                             /* mov eax, imm32 */
    memcpy(t + 4, &id, sizeof(id));
    t[8] = 0x0F; t[9] = 0x05;                /* syscall */
    t[10] = 0xC3;                            /* ret */
}

static u32 pe_section_flags(u32 chars) {
    u32 flags = 0;
    if (chars & PE_SCN_EXEC) flags |= LGY_SEG_X;
    if (chars & PE_SCN_WRITE) flags |= LGY_SEG_W;
    if (chars & PE_SCN_READ) flags |= LGY_SEG_R;
    return flags;
}

int user_load_pe(u64 pml4, const u8 *image, u64 size, u64 *entry_out,
                 u64 *image_base_out) {
    if (!user_pe_detect(image, size)) return -EINVAL;

    const pe_dos_t *dos = (const pe_dos_t *)image;
    const pe_coff_t *coff = (const pe_coff_t *)(image + dos->lfanew);
    if (coff->machine != PE_MACHINE_AMD64) return -EINVAL;
    if (coff->optsz < sizeof(pe_opt64_t)) return -EINVAL;

    const pe_opt64_t *opt = (const pe_opt64_t *)(coff + 1);
    if (opt->magic != PE_OPT_MAGIC_PLUS) return -EINVAL;
    if (coff->nsec == 0 || coff->nsec > PE_MAX_SECTIONS) return -EINVAL;

    u64 base = opt->image_base;
    if (opt->image_size == 0 || base < USER_BASE) return -EINVAL;
    if (base + opt->image_size > USER_SPACE_END) return -EINVAL;
    if (opt->entry >= opt->image_size) return -EINVAL;

    const pe_section_t *secs = (const pe_section_t *)((const u8 *)opt + coff->optsz);
    if ((const u8 *)secs + (u64)coff->nsec * sizeof(pe_section_t) > image + size)
        return -EINVAL;

    for (u16 i = 0; i < coff->nsec; i++) {
        const pe_section_t *s = &secs[i];
        u32 memsz = s->vsize ? s->vsize : s->rsize;
        if (memsz == 0) continue;
        if ((u64)s->roff + s->rsize > size) return -EINVAL;

        int rc = user_map_segment(pml4, image, base + s->vaddr, s->rsize,
                                  memsz, s->roff, pe_section_flags(s->chars));
        if (rc != 0) return rc;
    }

    /* Bridge page: image base at 0, command line at 8, heap arena at 520,
     * thunks from offset 1024. */
    u64 shim_pa = pmm_alloc_page();
    if (!shim_pa) return -ENOMEM;
    u8 *shim = (u8 *)phys_to_virt(shim_pa);
    memset(shim, 0, PAGE_SIZE);
    memcpy(shim, &base, sizeof(base));

    u32 thunks = 0, unknown = 0;
    if (opt->ndirs > PE_DIR_IMPORT && 112 + 16 <= coff->optsz) {
        const u32 *dirs = (const u32 *)((const u8 *)opt + 112);
        u32 imp_rva = dirs[PE_DIR_IMPORT * 2];

        const pe_import_t *imp = NULL;
        if (imp_rva) {
            imp = (const pe_import_t *)pe_rva(image, size, opt->header_size,
                                              secs, coff->nsec, imp_rva);
        }

        for (; imp && imp->name; imp++) {
            u32 iat_rva = imp->ft;
            u32 names_rva = imp->oft ? imp->oft : imp->ft;
            if (!iat_rva) break;

            for (u32 k = 0; thunks < PE_IMPORT_MAX; k++) {
                const u64 *slot = (const u64 *)pe_rva(image, size, opt->header_size,
                                                      secs, coff->nsec,
                                                      names_rva + k * 8);
                if (!slot || *slot == 0) break;

                int api = -1;
                u64 value = *slot;
                if (!(value >> 63)) {
                    const u8 *np = pe_rva(image, size, opt->header_size, secs,
                                          coff->nsec, (u32)value + 2);
                    int found = np ? pe_lookup((const char *)np) : -1;
                    if (found >= 0) {
                        api = found;
                    } else if (np) {
                        if (unknown < 6) {
                            kprintf("[pe] unimplemented import \"%s\"\n",
                                    (const char *)np);
                        }
                        unknown++;
                    }
                }

                pe_thunk(shim, thunks, api);
                u64 addr = WIN32_SHIM_BASE + WIN32_SHIM_THUNKS + (u64)thunks * 16;
                int rc = pe_poke(pml4, base + iat_rva + (u64)k * 8, &addr,
                                 sizeof(addr));
                if (rc != 0) {
                    pmm_free_page(shim_pa);
                    return rc;
                }
                thunks++;
            }
        }
    }

    /* The page holds executable trampolines and the writable command line. */
    if (user_map(pml4, WIN32_SHIM_BASE, shim_pa, PTE_WRITE) != 0) {
        pmm_free_page(shim_pa);
        return -ENOMEM;
    }

    kprintf("[pe] base %lx entry %lx imports %u unknown %u\n",
            base, base + opt->entry, thunks, unknown);

    *entry_out = base + opt->entry;
    if (image_base_out) *image_base_out = base;
    return 0;
}
