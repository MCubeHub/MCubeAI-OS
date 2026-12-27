#pragma once
/* Win32 (PE/COFF) compatibility layer.
 *
 * A .exe is loaded through the same path as a native LGY: the kernel maps the
 * PE sections at the image base, then rewrites the import address table so
 * every imported kernel32/user32 entry point lands on a small thunk. The thunk
 * is straight-line code inside the new process:
 *
 *     mov r10, rcx          ; Win64 passes arg0 in rcx, the syscall wants r10
 *     mov eax, SYS_WIN32_BASE + api
 *     syscall
 *     ret
 *
 * Both halves of the bridge therefore live in the kernel, and no user-space
 * DLL has to exist (or be trusted) for a console .exe to run.
 */

#include <mcube/types.h>
#include <mcube/syscall.h>

/* Bridged entry points. The order defines the thunk index; append only. */
enum {
    WIN32_GET_STD_HANDLE = 0,
    WIN32_WRITE_FILE,
    WIN32_WRITE_CONSOLE_A,
    WIN32_EXIT_PROCESS,
    WIN32_SLEEP,
    WIN32_GET_LAST_ERROR,
    WIN32_SET_LAST_ERROR,
    WIN32_GET_COMMAND_LINE_A,
    WIN32_GET_MODULE_HANDLE_A,
    WIN32_VIRTUAL_ALLOC,
    WIN32_VIRTUAL_FREE,
    WIN32_HEAP_ALLOC,
    WIN32_HEAP_FREE,
    WIN32_GET_PROCESS_HEAP,
    WIN32_GET_TICK_COUNT,
    WIN32_GET_CURRENT_PROCESS_ID,
    WIN32_IS_DEBUGGER_PRESENT,
    WIN32_COUNT
};

/* Win32 syscalls occupy their own range so they can never collide with the
 * Linux-compatible table or the graphics range. */
#define SYS_WIN32_BASE 0x300

/* The bridge page: header (image base, command line, heap arena) followed by
 * one 16-byte thunk per import. It is mapped into every PE process. */
#define WIN32_SHIM_BASE    0x0000000070000000ULL
#define WIN32_SHIM_THUNKS  1024ULL
#define WIN32_SHIM_SLOTS   240

int user_pe_detect(const u8 *image, u64 size);
int user_load_pe(u64 pml4_phys, const u8 *image, u64 size, u64 *entry_out,
                 u64 *image_base_out);
long win32_syscall(u32 api, syscall_frame_t *f);
