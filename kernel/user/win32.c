/* Win32 bridge: the kernel half of the PE import thunks.
 *
 * Argument registers follow the Win64 calling convention, not the syscall ABI:
 * the thunk moves arg0 (rcx) into r10 before `syscall`, and the remaining
 * arguments already sit in rdx/r8/r9 where this handler expects them.
 *
 * Everything here is intentionally small. A .exe gets console output, memory,
 * timing, exit and a command line; anything else returns 0 so that a binary
 * which imports one unsupported function still starts instead of dying.
 */

#include <mcube/win32.h>
#include <mcube/kernel.h>
#include <mcube/user.h>
#include <mcube/sched.h>
#include <mcube/timer.h>
#include <mcube/mm.h>

#define SHIM_CMDLINE_OFF 8ULL
#define SHIM_ARENA_OFF   520ULL
#define ARENA_BASE       0x0000000050000000ULL
#define ARENA_LIMIT      0x0000000060000000ULL
#define WRITE_CHUNK      1024ULL

/* Implemented in kernel/arch/x86_64/syscall.c but shared with this bridge so
 * WriteFile lands on the same file descriptor table as native programs. */
extern long sys_write(int fd, u64 ubuf, u64 len);
extern NORETURN void sys_exit(int status);

static u64 shim_get(u64 off) {
    u64 v = 0;
    if (copy_from_user(&v, (const void *)(uptr)(WIN32_SHIM_BASE + off),
                       sizeof(v)) != 0) {
        return 0;
    }
    return v;
}

static void shim_put(u64 off, u64 v) {
    copy_to_user((void *)(uptr)(WIN32_SHIM_BASE + off), &v, sizeof(v));
}

/* Bump arena for VirtualAlloc/HeapAlloc. Every process has its own address
 * space, so one fixed window is enough and no per-process bookkeeping leaks
 * into the task structure. */
static long win32_alloc(u64 size) {
    if (size == 0 || size > ARENA_LIMIT - ARENA_BASE) return 0;

    task_t *t = current_task();
    if (!t) return 0;

    u64 top = shim_get(SHIM_ARENA_OFF);
    if (top < ARENA_BASE || (top & (PAGE_SIZE - 1))) top = ARENA_BASE;

    u64 end = ALIGN_UP(top + size, PAGE_SIZE);
    if (end > ARENA_LIMIT) return 0;

    for (u64 va = top; va < end; va += PAGE_SIZE) {
        u64 pa = pmm_alloc_page();
        if (!pa) return 0;
        memset(phys_to_virt(pa), 0, PAGE_SIZE);
        if (user_map(t->pml4_phys, va, pa, PTE_WRITE | PTE_NX) != 0) {
            pmm_free_page(pa);
            return 0;
        }
    }

    shim_put(SHIM_ARENA_OFF, end);
    return (long)top;
}

static long win32_write(u64 ubuf, u64 len, u64 uwritten) {
    if (!ubuf || len == 0) {
        if (uwritten) {
            u32 zero = 0;
            copy_to_user((void *)(uptr)uwritten, &zero, sizeof(zero));
        }
        return 1;
    }
    if (len > 0x1000000ULL) len = 0x1000000ULL;

    u64 done = 0;
    while (done < len) {
        u64 chunk = MIN(len - done, WRITE_CHUNK);
        long n = sys_write(1, ubuf + done, chunk);
        if (n <= 0) break;
        done += (u64)n;
    }

    if (uwritten) {
        u32 count = (u32)done;
        copy_to_user((void *)(uptr)uwritten, &count, sizeof(count));
    }
    return 1;
}

long win32_syscall(u32 api, syscall_frame_t *f) {
    u64 a0 = f->r10;   /* Win64 arg0, moved out of rcx by the thunk */
    u64 a1 = f->rdx;
    u64 a2 = f->r8;
    u64 a3 = f->r9;

    switch (api) {
    case WIN32_GET_STD_HANDLE:
        return (long)(i64)(i32)a0;
    case WIN32_WRITE_FILE:
    case WIN32_WRITE_CONSOLE_A:
        return win32_write(a1, a2, a3);
    case WIN32_EXIT_PROCESS:
        sys_exit((int)a0);
    case WIN32_SLEEP:
        task_sleep_ms(a0 ? a0 : 1);
        return 0;
    case WIN32_GET_LAST_ERROR:
    case WIN32_SET_LAST_ERROR:
        return 0;
    case WIN32_GET_COMMAND_LINE_A:
        return (long)(WIN32_SHIM_BASE + SHIM_CMDLINE_OFF);
    case WIN32_GET_MODULE_HANDLE_A:
        return a0 ? 0 : (long)shim_get(0);
    case WIN32_VIRTUAL_ALLOC:
        return win32_alloc(a1);      /* (addr, size, type, protect) */
    case WIN32_HEAP_ALLOC:
        return win32_alloc(a2);      /* (heap, flags, size) */
    case WIN32_VIRTUAL_FREE:
    case WIN32_HEAP_FREE:
        return 1;
    case WIN32_GET_PROCESS_HEAP:
        return 1;
    case WIN32_GET_TICK_COUNT:
        return (long)(u32)timer_uptime_ms();
    case WIN32_GET_CURRENT_PROCESS_ID: {
        task_t *t = current_task();
        return t ? (long)t->pid : 0;
    }
    case WIN32_IS_DEBUGGER_PRESENT:
        return 0;
    default:
        return 0;
    }
}
