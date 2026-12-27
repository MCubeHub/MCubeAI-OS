/* System call MSR setup and dispatcher.
 *
 * The heavy lifting (address-space checks, ELF loading) lives in
 * kernel/user/process.c; this file only validates the call number and routes
 * arguments to kernel services. Every pointer is bounded by copy_*_user.
 */

#include <mcube/syscall.h>
#include <mcube/kernel.h>
#include <mcube/io.h>
#include <mcube/sched.h>
#include <mcube/percpu.h>
#include <mcube/user.h>
#include <mcube/timer.h>
#include <mcube/vfs.h>
#include <mcube/tty.h>
#include <mcube/net.h>
#include <mcube/mm.h>
#include <mcube/pipe.h>
#include <mcube/user.h>
#include <mcube/ai.h>
#include <mcube/acpi.h>
#include <mcube/usb.h>
#include <mcube/win32.h>

struct pipe_end;

/* Selectors: kernel code 0x08, kernel data 0x10, user data 0x18, user code
 * 0x20. STAR encodes both the syscall and sysret pairs. */
#define KERNEL_CS 0x08
#define KERNEL_DS 0x10

#define USER_IO_MAX (1ULL << 20)
#define EXEC_MAX_VEC 32

extern void syscall_entry(void);

void syscall_init(void) {
    u64 star = ((u64)KERNEL_DS << 48) | ((u64)KERNEL_CS << 32);

    write_msr(MSR_STAR, star);
    write_msr(MSR_LSTAR, (u64)(uptr)syscall_entry);
    /* Clear TF/IF/DF on entry; keep everything else as the user had it. */
    write_msr(MSR_FMASK, 0x700);

    u64 efer = read_msr(MSR_EFER);
    write_msr(MSR_EFER, efer | 1u); /* SCE */

    kprintf("[syscall] armed: STAR=%p LSTAR=%p FMASK=0x700, SCE=1\n",
            (void *)star, (void *)syscall_entry);
}

static int copy_path_from_user(char *dst, u64 usrc, usize max) {
    if (!usrc) return -EFAULT;
    for (usize i = 0; i < max; i++) {
        if (copy_from_user(&dst[i], (const void *)(uptr)(usrc + i), 1) != 0) {
            return -EFAULT;
        }
        if (dst[i] == 0) return 0;
    }
    return -ENAMETOOLONG;
}

static vfs_file_t **current_files(void) {
    task_t *t = current_task();
    return t ? t->files : NULL;
}

/* Resolve a user path against the task's working directory. */
static int make_path(char *dst, u64 upath) {
    char raw[VFS_PATH_MAX];
    int rc = copy_path_from_user(raw, upath, sizeof(raw));
    if (rc != 0) return rc;

    task_t *t = current_task();
    if (raw[0] == '/' || !t || t->cwd[0] != '/') {
        usize n = strlen(raw);
        if (n >= VFS_PATH_MAX) return -ENAMETOOLONG;
        memcpy(dst, raw, n + 1);
        return 0;
    }

    usize clen = strlen(t->cwd);
    usize rlen = strlen(raw);
    if (clen + 1 + rlen >= VFS_PATH_MAX) return -ENAMETOOLONG;
    memcpy(dst, t->cwd, clen);
    dst[clen] = '/';
    memcpy(dst + clen + 1, raw, rlen + 1);
    return 0;
}

static int fd_alloc(vfs_file_t **files, vfs_file_t *f) {
    if (!files) return -ESRCH;
    task_t *t = current_task();
    for (int i = 3; i < VFS_MAX_FDS; i++) {
        if (!files[i] && !(t && t->socks[i]) && !(t && t->pipes[i])) {
            files[i] = f;
            return i;
        }
    }
    return -ENFILE;
}

static vfs_file_t *fd_get(vfs_file_t **files, int fd) {
    if (!files || fd < 0 || fd >= VFS_MAX_FDS) return NULL;
    return files[fd];
}

/* ---- sockets ------------------------------------------------------- */

static struct net_socket *sock_get(int fd) {
    task_t *t = current_task();
    if (!t || fd < 3 || fd >= VFS_MAX_FDS) return NULL;
    return t->socks[fd];
}

static int fd_alloc_socket(struct net_socket *s) {
    task_t *t = current_task();
    if (!t) return -ESRCH;
    for (int i = 3; i < VFS_MAX_FDS; i++) {
        if (!t->files[i] && !t->socks[i] && !t->pipes[i]) {
            t->socks[i] = s;
            return i;
        }
    }
    return -ENFILE;
}

static u32 be32_to_host(u32 v) {
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) |
           ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
}

static u16 be16_to_host(u16 v) {
    return (u16)((v >> 8) | (v << 8));
}

static u32 host_to_be32(u32 v) { return be32_to_host(v); }
static u16 host_to_be16(u16 v) { return be16_to_host(v); }

static int sockaddr_from_user(u64 uaddr, u64 addrlen, u32 *ip, u16 *port) {
    mcube_sockaddr_in_t sa;
    if (!uaddr) return -EINVAL;
    if (addrlen < sizeof(sa)) return -EINVAL;
    if (copy_from_user(&sa, (const void *)(uptr)uaddr, sizeof(sa)) != 0) {
        return -EFAULT;
    }
    if (sa.sin_family != AF_INET) return -EAFNOSUPPORT;
    *ip = be32_to_host(sa.sin_addr);
    *port = be16_to_host(sa.sin_port);
    return 0;
}

static long sys_socket(int domain, int type, int protocol) {
    UNUSED(protocol);
    if (domain != AF_INET) return -EAFNOSUPPORT;
    if (type != SOCK_DGRAM && type != SOCK_STREAM) return -EPROTONOSUPPORT;

    struct net_socket *s = net_socket_open(type);
    if (!s) return -ENFILE;

    int fd = fd_alloc_socket(s);
    if (fd < 0) {
        net_socket_close(s);
        return fd;
    }
    return fd;
}

static long sys_bind(int fd, u64 uaddr, u64 addrlen) {
    struct net_socket *s = sock_get(fd);
    if (!s) return -ENOTSOCK;

    u32 ip;
    u16 port;
    int rc = sockaddr_from_user(uaddr, addrlen, &ip, &port);
    if (rc != 0) return rc;
    return net_socket_bind(s, ip, port);
}

static long sys_connect(int fd, u64 uaddr, u64 addrlen) {
    struct net_socket *s = sock_get(fd);
    if (!s) return -ENOTSOCK;

    u32 ip;
    u16 port;
    int rc = sockaddr_from_user(uaddr, addrlen, &ip, &port);
    if (rc != 0) return rc;
    return net_socket_connect(s, ip, port);
}

static long sys_sendto(int fd, u64 ubuf, u64 len, u64 uaddr, u64 addrlen) {
    struct net_socket *s = sock_get(fd);
    if (!s) return -ENOTSOCK;
    if (len > NET_MTU - 8 - 20) return -EINVAL;

    u32 ip = 0;
    u16 port = 0;
    if (uaddr) {
        int rc = sockaddr_from_user(uaddr, addrlen, &ip, &port);
        if (rc != 0) return rc;
    }

    u8 kbuf[NET_MTU];
    if (len && copy_from_user(kbuf, (const void *)(uptr)ubuf, len) != 0) {
        return -EFAULT;
    }

    int rc;
    if (uaddr) rc = net_socket_sendto(s, kbuf, len, ip, port);
    else       rc = net_socket_send(s, kbuf, len);
    return rc;
}

static long sys_recvfrom(int fd, u64 ubuf, u64 len, u64 uaddr, u64 uaddrlen) {
    struct net_socket *s = sock_get(fd);
    if (!s) return -ENOTSOCK;
    if (len > USER_IO_MAX) return -EINVAL;

    u8 kbuf[NET_MTU];
    u64 want = MIN(len, (u64)sizeof(kbuf));
    u32 ip = 0;
    u16 port = 0;

    int rc = net_socket_recvfrom(s, kbuf, want, &ip, &port);
    if (rc < 0) return rc;
    if (copy_to_user((void *)(uptr)ubuf, kbuf, (u64)rc) != 0) return -EFAULT;

    if (uaddr) {
        u32 alen = 0;
        if (copy_from_user(&alen, (const void *)(uptr)uaddrlen, sizeof(alen)) != 0) {
            return -EFAULT;
        }
        if (alen >= sizeof(mcube_sockaddr_in_t)) {
            mcube_sockaddr_in_t sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port = host_to_be16(port);
            sa.sin_addr = host_to_be32(ip);
            if (copy_to_user((void *)(uptr)uaddr, &sa, sizeof(sa)) != 0) {
                return -EFAULT;
            }
            alen = sizeof(sa);
            if (copy_to_user((void *)(uptr)uaddrlen, &alen, sizeof(alen)) != 0) {
                return -EFAULT;
            }
        }
    }
    return rc;
}

/* ---- console ------------------------------------------------------- */

static long console_write(u64 ubuf, u64 len) {
    if (len > USER_IO_MAX) return -EINVAL;

    char buf[256];
    u64 done = 0;
    while (done < len) {
        u64 chunk = MIN(len - done, (u64)sizeof(buf));
        if (copy_from_user(buf, (const void *)(uptr)(ubuf + done), chunk) != 0) {
            return done ? (long)done : -EFAULT;
        }
        for (u64 i = 0; i < chunk; i++) kputc(buf[i]);
        done += chunk;
    }
    return (long)done;
}

/* ---- file descriptor calls ---------------------------------------- */

static long sys_open(u64 upath, int flags) {
    char path[VFS_PATH_MAX];
    int rc = make_path(path, upath);
    if (rc != 0) return rc;

    flags &= (VFS_O_ACCMODE | VFS_O_CREAT | VFS_O_TRUNC | VFS_O_APPEND);

    vfs_file_t *f = NULL;
    rc = vfs_open(path, flags, &f);
    if (rc != 0) return rc;

    vfs_file_t **files = current_files();
    int fd = fd_alloc(files, f);
    if (fd < 0) {
        vfs_close(f);
        return fd;
    }
    return fd;
}

static long sys_close(int fd) {
    task_t *t = current_task();
    if (t && fd >= 3 && fd < VFS_MAX_FDS) {
        if (t->socks[fd]) {
            net_socket_close(t->socks[fd]);
            t->socks[fd] = NULL;
            return 0;
        }
        if (t->pipes[fd]) {
            pipe_end_close(t->pipes[fd]);
            t->pipes[fd] = NULL;
            return 0;
        }
    }

    vfs_file_t **files = current_files();
    vfs_file_t *f = fd_get(files, fd);
    if (!f) return -EBADF;
    files[fd] = NULL;
    return vfs_close(f);
}

static long sys_read(int fd, u64 ubuf, u64 len) {
    if (len > USER_IO_MAX) return -EINVAL;
    if (len == 0) return 0;

    task_t *t = current_task();
    if (t && fd >= 0 && fd < VFS_MAX_FDS && t->pipes[fd]) {
        char buf[512];
        long n = pipe_read(t->pipes[fd], buf, MIN(len, (u64)sizeof(buf)));
        if (n <= 0) return n;
        if (copy_to_user((void *)(uptr)ubuf, buf, (u64)n) != 0) return -EFAULT;
        return n;
    }

    vfs_file_t *f = fd_get(current_files(), fd);
    if (f) {
        char buf[512];
        u64 done = 0;
        while (done < len) {
            u64 chunk = MIN(len - done, (u64)sizeof(buf));
            long n = vfs_read(f, buf, chunk);
            if (n < 0) return done ? (long)done : n;
            if (n == 0) break;
            if (copy_to_user((void *)(uptr)(ubuf + done), buf, (u64)n) != 0) {
                return done ? (long)done : -EFAULT;
            }
            done += (u64)n;
            if ((u64)n < chunk) break;
        }
        return (long)done;
    }

    if (fd == 0) {
        char buf[256];
        long n = tty_read(buf, MIN(len, (u64)sizeof(buf)));
        if (n <= 0) return n;
        if (copy_to_user((void *)(uptr)ubuf, buf, (u64)n) != 0) return -EFAULT;
        return n;
    }

    return -EBADF;
}

static long sys_write_nb(int fd, u64 ubuf, u64 len) {
    /* Pipe-only: file and console writes never block for long, and the desktop
     * is the only caller. The buffer is small because this is used for fixed
     * GUI event records, not bulk data. */
    if (len > 512) return -EINVAL;

    task_t *t = current_task();
    if (!t || fd < 0 || fd >= VFS_MAX_FDS || !t->pipes[fd]) return -EBADF;

    char buf[512];
    if (copy_from_user(buf, (const void *)(uptr)ubuf, len) != 0) return -EFAULT;
    return pipe_write_nb(t->pipes[fd], buf, len);
}

/* Shared with the Win32 bridge (WriteFile). */
long sys_write(int fd, u64 ubuf, u64 len) {
    if (len > USER_IO_MAX) return -EINVAL;

    task_t *t = current_task();
    if (t && fd >= 0 && fd < VFS_MAX_FDS && t->pipes[fd]) {
        char buf[512];
        u64 done = 0;
        while (done < len) {
            u64 chunk = MIN(len - done, (u64)sizeof(buf));
            if (copy_from_user(buf, (const void *)(uptr)(ubuf + done), chunk) != 0) {
                return done ? (long)done : -EFAULT;
            }
            long n = pipe_write(t->pipes[fd], buf, chunk);
            if (n < 0) return done ? (long)done : n;
            done += (u64)n;
        }
        return (long)done;
    }

    vfs_file_t *f = fd_get(current_files(), fd);
    if (!f && (fd == 1 || fd == 2)) return console_write(ubuf, len);
    if (!f) return -EBADF;

    char buf[512];
    u64 done = 0;
    while (done < len) {
        u64 chunk = MIN(len - done, (u64)sizeof(buf));
        if (copy_from_user(buf, (const void *)(uptr)(ubuf + done), chunk) != 0) {
            return done ? (long)done : -EFAULT;
        }
        long n = vfs_write(f, buf, chunk);
        if (n < 0) return done ? (long)done : n;
        if (n == 0) break;
        done += (u64)n;
        if ((u64)n < chunk) break;
    }
    return (long)done;
}

static long sys_stat(u64 upath, u64 ustat) {
    char path[VFS_PATH_MAX];
    int rc = make_path(path, upath);
    if (rc != 0) return rc;

    vfs_stat_t st;
    rc = vfs_stat(path, &st);
    if (rc != 0) return rc;
    if (copy_to_user((void *)(uptr)ustat, &st, sizeof(st)) != 0) return -EFAULT;
    return 0;
}

static long sys_fstat(int fd, u64 ustat) {
    vfs_file_t *f = fd_get(current_files(), fd);
    if (!f) return -EBADF;

    vfs_stat_t st;
    int rc = vfs_fstat(f, &st);
    if (rc != 0) return rc;
    if (copy_to_user((void *)(uptr)ustat, &st, sizeof(st)) != 0) return -EFAULT;
    return 0;
}

static long sys_getdents64(int fd, u64 ubuf, u64 len) {
    vfs_file_t *f = fd_get(current_files(), fd);
    if (!f) return -EBADF;

    u64 done = 0;
    while (done + sizeof(vfs_dirent_t) <= len) {
        vfs_dirent_t ent;
        int rc = vfs_readdir(f, (u32)f->offset, &ent);
        if (rc == -ENOENT) break;
        if (rc != 0) return done ? (long)done : rc;
        if (copy_to_user((void *)(uptr)(ubuf + done), &ent, sizeof(ent)) != 0) {
            return done ? (long)done : -EFAULT;
        }
        f->offset++;
        done += sizeof(ent);
    }
    return (long)done;
}

static long sys_unlink(u64 upath) {
    char path[VFS_PATH_MAX];
    int rc = make_path(path, upath);
    if (rc != 0) return rc;
    return vfs_unlink(path);
}

static long sys_mkdir(u64 upath) {
    char path[VFS_PATH_MAX];
    int rc = make_path(path, upath);
    if (rc != 0) return rc;
    return vfs_mkdir(path);
}

static long sys_chdir(u64 upath) {
    char path[VFS_PATH_MAX];
    int rc = make_path(path, upath);
    if (rc != 0) return rc;

    vfs_stat_t st;
    rc = vfs_stat(path, &st);
    if (rc != 0) return rc;
    if (st.type != VFS_TYPE_DIR) return -ENOTDIR;

    task_t *t = current_task();
    if (!t) return -ESRCH;
    strncpy(t->cwd, path, sizeof(t->cwd) - 1);
    t->cwd[sizeof(t->cwd) - 1] = 0;
    return 0;
}

static long sys_getcwd(u64 ubuf, u64 size) {
    task_t *t = current_task();
    if (!t || !ubuf) return -EINVAL;
    usize n = strlen(t->cwd) + 1;
    if (size < n) return -ERANGE;
    if (copy_to_user((void *)(uptr)ubuf, t->cwd, n) != 0) return -EFAULT;
    return (long)n;
}

NORETURN void sys_exit(int status) {
    task_t *t = current_task();
    if (t) {
        task_set_exit_status(status);
        kprintf("[user] pid %u (%s) exited, status %d\n", t->pid, t->name, status);
    }
    thread_exit();
}

/* ---- process control ----------------------------------------------- */

static long sys_brk(u64 addr) {
    task_t *t = current_task();
    if (!t) return -ESRCH;
    if (addr == 0) return (long)t->brk;
    int rc = user_brk_set(t->pml4_phys, &t->brk, &t->brk_end, addr);
    if (rc != 0) return rc;
    return (long)t->brk;
}

static long sys_fork(syscall_frame_t *f) {
    task_t *t = current_task();
    if (!t || !t->pml4_phys) return -EINVAL;

    u64 child_as = user_as_clone(t->pml4_phys);
    if (!child_as) return -ENOMEM;

    task_t *child = task_create_user_fork(t->name, f, child_as);
    if (!child) {
        user_as_destroy(child_as);
        return -ENOMEM;
    }
    child->ppid = t->pid;
    child->brk = t->brk;
    child->brk_end = t->brk_end;
    memcpy(child->cwd, t->cwd, sizeof(child->cwd));

    /* The child shares the parent's open descriptors (like POSIX fork). */
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (t->files[i]) {
            t->files[i]->refs++;
            child->files[i] = t->files[i];
        }
        if (t->socks[i]) {
            net_socket_ref(t->socks[i]);
            child->socks[i] = t->socks[i];
        }
        if (t->pipes[i]) {
            pipe_end_ref(t->pipes[i]);
            child->pipes[i] = t->pipes[i];
        }
    }
    return (long)child->pid;
}

static int copy_user_str(char *dst, usize cap, u64 usrc) {
    for (usize i = 0; i < cap; i++) {
        if (copy_from_user(&dst[i], (const void *)(uptr)(usrc + i), 1) != 0) {
            return -EFAULT;
        }
        if (dst[i] == 0) return 0;
    }
    return -ENAMETOOLONG;
}

static int copy_user_vec(char **kvec, int max, char *buf, usize cap, u64 uvec) {
    if (!uvec) return 0;

    usize used = 0;
    int n = 0;
    while (n < max) {
        u64 ptr = 0;
        if (copy_from_user(&ptr, (const void *)(uptr)(uvec + (u64)n * 8),
                           sizeof(ptr)) != 0) {
            return -EFAULT;
        }
        if (!ptr) break;
        int rc = copy_user_str(buf + used, cap - used, ptr);
        if (rc != 0) return rc;
        kvec[n] = buf + used;
        used += strlen(buf + used) + 1;
        n++;
    }
    kvec[n] = NULL;
    return n;
}

/* Load an ELF and build a fresh address space + argument stack. Shared by
 * execve() and spawn() so both use exactly the same validation rules. */
typedef struct exec_req {
    u8 *image;
    char *argbuf;
    char *envbuf;
    char *kargv[EXEC_MAX_VEC + 1];
    char *kenvp[EXEC_MAX_VEC + 1];
    u64 image_size;
    u64 entry;
    u64 rsp;
    u64 new_as;
    char path[VFS_PATH_MAX];
} exec_req_t;

static void exec_req_free(exec_req_t *r) {
    kfree(r->image);
    kfree(r->argbuf);
    kfree(r->envbuf);
    r->image = NULL;
    r->argbuf = NULL;
    r->envbuf = NULL;
}

static int exec_req_load(exec_req_t *r, u64 upath, u64 uargv, u64 uenvp) {
    memset(r, 0, sizeof(*r));

    int rc = make_path(r->path, upath);
    if (rc != 0) return rc;

    vfs_file_t *vf = NULL;
    rc = vfs_open(r->path, VFS_O_RDONLY, &vf);
    if (rc != 0) return rc;

    vfs_stat_t st;
    rc = vfs_fstat(vf, &st);
    if (rc != 0) { vfs_close(vf); return rc; }
    if (st.type != VFS_TYPE_FILE || st.size < 64 || st.size > (4u << 20)) {
        vfs_close(vf);
        return -EINVAL;
    }

    r->image = kmalloc(st.size);
    r->argbuf = kmalloc(2048);
    r->envbuf = kmalloc(2048);
    if (!r->image || !r->argbuf || !r->envbuf) {
        exec_req_free(r);
        vfs_close(vf);
        return -ENOMEM;
    }

    u64 done = 0;
    while (done < st.size) {
        long n = vfs_read(vf, r->image + done, st.size - done);
        if (n <= 0) break;
        done += (u64)n;
    }
    vfs_close(vf);
    if (done != st.size) {
        exec_req_free(r);
        return -EIO;
    }
    r->image_size = st.size;

    rc = copy_user_vec(r->kargv, EXEC_MAX_VEC, r->argbuf, 2048, uargv);
    if (rc < 0) goto fail;
    if (rc == 0) {
        r->kargv[0] = r->path;
        r->kargv[1] = NULL;
    }
    rc = copy_user_vec(r->kenvp, EXEC_MAX_VEC, r->envbuf, 2048, uenvp);
    if (rc < 0) goto fail;

    rc = user_exec(r->image, st.size, r->kargv, r->kenvp,
                   &r->entry, &r->rsp, &r->new_as);
    if (rc != 0) goto fail;
    return 0;

fail:
    exec_req_free(r);
    return rc;
}

static long sys_execve(u64 upath, u64 uargv, u64 uenvp, syscall_frame_t *f) {
    exec_req_t r;
    int rc = exec_req_load(&r, upath, uargv, uenvp);
    if (rc != 0) return rc;

    task_t *t = current_task();
    u64 old_as = t->pml4_phys;

    /* exec keeps the same task, so its name has to be refreshed here. Without
     * this every program the shell starts stays "init" in Task Manager and in
     * fault reports, which makes a crash impossible to attribute. */
    const char *name = r.path;
    for (const char *p = r.path; *p; p++)
        if (*p == '/') name = p + 1;
    strncpy(t->name, name, sizeof(t->name) - 1);
    t->name[sizeof(t->name) - 1] = 0;

    t->pml4_phys = r.new_as;
    t->user_entry = r.entry;
    t->user_stack_top = USER_STACK_TOP;
    t->brk = user_brk_default();
    t->brk_end = user_brk_default();
    write_cr3(r.new_as);

    f->user_rip = r.entry;
    f->user_rsp = r.rsp;

    if (old_as) user_as_destroy(old_as);
    exec_req_free(&r);
    return 0;
}

/* spawn(): load an ELF into a brand-new address space and install two
 * descriptors as fd 3/4. This is how the desktop starts applications without
 * copying its (potentially large) heap the way fork() would. */
static long sys_spawn(u64 upath, u64 uargv, u64 uenvp, u64 ufds) {
    exec_req_t r;
    int rc = exec_req_load(&r, upath, uargv, uenvp);
    if (rc != 0) return rc;

    task_t *parent = current_task();
    const char *name = r.path;
    for (const char *p = r.path; *p; p++) {
        if (*p == '/') name = p + 1;
    }

    task_t *child = task_create_user(name, r.entry, r.rsp, r.new_as);
    if (!child) {
        user_as_destroy(r.new_as);
        exec_req_free(&r);
        return -ENOMEM;
    }

    child->ppid = parent ? parent->pid : 0;
    child->brk = user_brk_default();
    child->brk_end = user_brk_default();
    if (parent) memcpy(child->cwd, parent->cwd, sizeof(child->cwd));

    int fds[2] = { -1, -1 };
    if (ufds && parent &&
        copy_from_user(fds, (const void *)(uptr)ufds, sizeof(fds)) == 0) {
        for (int k = 0; k < 2; k++) {
            int src = fds[k];
            int dst = 3 + k;
            if (src < 0 || src >= VFS_MAX_FDS) continue;
            if (parent->files[src]) {
                parent->files[src]->refs++;
                child->files[dst] = parent->files[src];
            } else if (parent->socks[src]) {
                net_socket_ref(parent->socks[src]);
                child->socks[dst] = parent->socks[src];
            } else if (parent->pipes[src]) {
                pipe_end_ref(parent->pipes[src]);
                child->pipes[dst] = parent->pipes[src];
            }
        }
    }

    exec_req_free(&r);
    return (long)child->pid;
}

static long sys_wait4(int pid, u64 ustatus, int options) {
    UNUSED(options);
    if (pid < 0) pid = 0;
    int status = 0;
    int rc = task_wait((u32)pid, &status);
    if (rc < 0) return rc;
    if (ustatus && copy_to_user((void *)(uptr)ustatus, &status,
                                sizeof(status)) != 0) {
        return -EFAULT;
    }
    return rc;
}

static long sys_getppid(void) {
    task_t *t = current_task();
    return t ? (long)t->ppid : -ESRCH;
}

/* ---- pipes and descriptor duplication ------------------------------ */

static int fd_slot_free(task_t *t, int i) {
    return !t->files[i] && !t->socks[i] && !t->pipes[i];
}

static void fd_copy(task_t *t, int from, int to) {
    t->files[to] = t->files[from];
    t->socks[to] = t->socks[from];
    t->pipes[to] = t->pipes[from];

    if (t->files[to]) t->files[to]->refs++;
    else if (t->socks[to]) net_socket_ref(t->socks[to]);
    else if (t->pipes[to]) pipe_end_ref(t->pipes[to]);
}

static void fd_close_slot(task_t *t, int fd) {
    if (t->files[fd]) {
        vfs_close(t->files[fd]);
        t->files[fd] = NULL;
    } else if (t->socks[fd]) {
        net_socket_close(t->socks[fd]);
        t->socks[fd] = NULL;
    } else if (t->pipes[fd]) {
        pipe_end_close(t->pipes[fd]);
        t->pipes[fd] = NULL;
    }
}

static long sys_pipe(u64 ufds) {
    task_t *t = current_task();
    if (!t || !ufds) return -EINVAL;

    struct pipe_end *r = NULL;
    struct pipe_end *w = NULL;
    int rc = pipe_create(&r, &w);
    if (rc != 0) return rc;

    int fds[2] = { -1, -1 };
    for (int i = 3; i < VFS_MAX_FDS && fds[1] < 0; i++) {
        if (!fd_slot_free(t, i)) continue;
        if (fds[0] < 0) fds[0] = i;
        else fds[1] = i;
    }
    if (fds[1] < 0) {
        pipe_end_close(r);
        pipe_end_close(w);
        return -ENFILE;
    }

    t->pipes[fds[0]] = r;
    t->pipes[fds[1]] = w;

    int out[2] = { fds[0], fds[1] };
    if (copy_to_user((void *)(uptr)ufds, out, sizeof(out)) != 0) {
        fd_close_slot(t, fds[0]);
        fd_close_slot(t, fds[1]);
        return -EFAULT;
    }
    return 0;
}

static long sys_dup(int oldfd) {
    task_t *t = current_task();
    if (!t || oldfd < 0 || oldfd >= VFS_MAX_FDS) return -EBADF;
    if (fd_slot_free(t, oldfd)) return -EBADF;

    for (int i = 3; i < VFS_MAX_FDS; i++) {
        if (fd_slot_free(t, i)) {
            fd_copy(t, oldfd, i);
            return i;
        }
    }
    return -ENFILE;
}

static long sys_dup2(int oldfd, int newfd) {
    task_t *t = current_task();
    if (!t || oldfd < 0 || oldfd >= VFS_MAX_FDS ||
        newfd < 0 || newfd >= VFS_MAX_FDS) {
        return -EBADF;
    }
    if (fd_slot_free(t, oldfd)) return -EBADF;
    if (oldfd == newfd) return newfd;

    fd_close_slot(t, newfd);
    fd_copy(t, oldfd, newfd);
    return newfd;
}

/* ---- M8: framebuffer, input, poll, time, task info ----------------- */

static long sys_fb_info(u64 uinfo) {
    mcube_fb_info_t info;
    int rc = fb_get_info(&info);
    if (rc != 0) return rc;
    if (copy_to_user((void *)(uptr)uinfo, &info, sizeof(info)) != 0) {
        return -EFAULT;
    }
    return 0;
}

static long sys_fb_map(void) {
    task_t *t = current_task();
    if (!t || !t->pml4_phys) return -ESRCH;

    mcube_fb_info_t info;
    int rc = fb_get_info(&info);
    if (rc != 0) return rc;

    u64 size = ALIGN_UP(info.size, PAGE_SIZE);
    for (u64 off = 0; off < size; off += PAGE_SIZE) {
        /* PAT index 1 (see pat_init), i.e. write-combining: the desktop
         * repaints whole rectangles, and UC makes that dominated by per-pixel
         * bus traffic on emulated hardware. */
        rc = user_map(t->pml4_phys, MCUBE_FB_USER_BASE + off,
                      info.phys + off, PTE_WRITE | PTE_PWT | PTE_NX | PTE_SHARED);
        if (rc != 0) return rc;
    }

    /* The display server owns the screen from now on: keep kernel messages on
     * the serial console so they cannot corrupt the desktop. */
    fb_console_disable();
    input_mouse_bounds(info.width, info.height);
    return (long)MCUBE_FB_USER_BASE;
}

static long sys_input_poll(u64 uev) {
    input_event_t ev;
    if (!input_pop(&ev)) return 0;
    if (copy_to_user((void *)(uptr)uev, &ev, sizeof(ev)) != 0) return -EFAULT;
    return 1;
}

static int poll_fd_ready(task_t *t, int fd, short events) {
    if (!t || fd < 0) return 0;
    if (!(events & MCUBE_POLLIN)) return 0;

    if (fd < VFS_MAX_FDS) {
        if (t->pipes[fd]) return pipe_readable(t->pipes[fd]);
        if (t->socks[fd]) return net_socket_readable(t->socks[fd]);
        if (t->files[fd]) return 1;
    }
    if (fd == 0) return tty_pending();
    return 0;
}

#define POLL_MAX_FDS 64

static long sys_poll(u64 upfds, u64 nfds, i64 timeout_ms) {
    task_t *t = current_task();
    if (!t || !upfds || nfds == 0 || nfds > POLL_MAX_FDS) return -EINVAL;

    mcube_pollfd_t fds[POLL_MAX_FDS];
    if (copy_from_user(fds, (const void *)(uptr)upfds,
                       nfds * sizeof(mcube_pollfd_t)) != 0) {
        return -EFAULT;
    }

    for (;;) {
        int ready = 0;
        for (u64 i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (poll_fd_ready(t, fds[i].fd, fds[i].events)) {
                fds[i].revents = MCUBE_POLLIN;
                ready++;
            }
        }
        if (ready > 0 || timeout_ms == 0) {
            if (copy_to_user((void *)(uptr)upfds, fds,
                             nfds * sizeof(mcube_pollfd_t)) != 0) {
                return -EFAULT;
            }
            return ready;
        }
        task_sleep_ms(1);
        if (timeout_ms > 0) timeout_ms--;
    }
}

static long sys_time(u64 utime) {
    mcube_time_t ts;
    ts.uptime_ms = timer_uptime_ms();
    ts.epoch = timer_now_unix();
    ts.ticks = timer_ticks();
    if (copy_to_user((void *)(uptr)utime, &ts, sizeof(ts)) != 0) return -EFAULT;
    return 0;
}

#define TASKINFO_MAX 64

static long sys_taskinfo(u64 ubuf, u64 max) {
    if (!ubuf || max == 0) return -EINVAL;
    if (max > TASKINFO_MAX) max = TASKINFO_MAX;

    mcube_task_info_t *tmp = kmalloc((usize)(max * sizeof(*tmp)));
    if (!tmp) return -ENOMEM;
    u32 n = task_snapshot(tmp, (u32)max);
    int rc = 0;
    if (n && copy_to_user((void *)(uptr)ubuf, tmp,
                          (u64)n * sizeof(*tmp)) != 0) {
        rc = -EFAULT;
    }
    kfree(tmp);
    return rc != 0 ? rc : (long)n;
}

static long sys_kill(u32 pid, int sig) {
    if (sig != MCUBE_SIGTERM && sig != 9) return -EINVAL;
    return task_kill(pid, 128 + sig);
}

/* Boot-time hardware inventory. ubuf == 0 queries the ABI size. */
static long sys_hwinfo(u64 ubuf, u64 usize) {
    const mcube_hw_info_t *hw = hw_info_get();
    if (hw->version != MCUBE_HWINFO_VERSION) return -ENODEV;
    if (!ubuf) return (long)sizeof(*hw);
    if (usize < sizeof(*hw)) return -EINVAL;
    if (copy_to_user((void *)(uptr)ubuf, hw, sizeof(*hw)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/* ---- power and network inventory ----------------------------------- */

/* 0 = reboot, 1 = power off, 2 = halt. All three are terminal. */
static long sys_power(int action) {
    switch (action) {
    case MCUBE_POWER_REBOOT: reboot_now(); return 0;
    case MCUBE_POWER_OFF:    power_off(); return 0;
    default:                 halt_forever();
    }
}

/* Resolve a host name to an IPv4 address (host byte order). */
static long sys_dns(u64 uname, u64 uout) {
    char name[128];
    if (!uname || !uout) return -EINVAL;

    int n = 0;
    for (;;) {
        char c;
        if (n >= (int)sizeof(name) - 1) return -ENAMETOOLONG;
        if (copy_from_user(&c, (const void *)(uptr)(uname + (u64)n), 1) != 0)
            return -EFAULT;
        name[n++] = c;
        if (c == 0) break;
    }

    u32 ip = 0;
    int rc = net_dns_lookup(name, &ip, 3000);
    if (rc != 0) return rc < 0 ? rc : -ETIMEDOUT;
    if (copy_to_user((void *)(uptr)uout, &ip, sizeof(ip)) != 0) return -EFAULT;
    return 0;
}

static long sys_netinfo(u64 ubuf) {
    if (!ubuf) return (long)sizeof(mcube_net_info_t);

    mcube_net_info_t info;
    memset(&info, 0, sizeof(info));
    info.ip = net_my_ip();
    info.gateway = net_gateway();
    info.netmask = net_netmask();
    info.link_up = net_my_mac() ? 1 : 0;
    const u8 *mac = net_my_mac();
    if (mac) memcpy(info.mac, mac, ETH_ALEN);

    if (copy_to_user((void *)(uptr)ubuf, &info, sizeof(info)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/* Power-source telemetry. ubuf == 0 queries the ABI size.
 *
 * The reading comes from the ACPI battery methods (_BST/_BIF/_BIX) through the
 * minimal AML evaluator, so a machine whose firmware exposes a pack reports a
 * real charge level. When the methods cannot be evaluated `has_percent` stays
 * 0 and the shell draws the battery glyph without a number. */
static long sys_battery(u64 ubuf) {
    if (!ubuf) return (long)sizeof(mcube_battery_info_t);

    mcube_battery_info_t info;
    memset(&info, 0, sizeof(info));

    acpi_battery_state_t st;
    if (acpi_battery_read(&st) == 0) {
        info.present = st.present;
        info.ac_online = st.ac_online;
        info.charging = st.charging;
        info.has_percent = st.has_percent;
        info.percent = st.percent;
        info.minutes_left = st.minutes_left;
    } else {
        info.ac_online = 1;      /* every platform we boot has mains power */
    }

    if (copy_to_user((void *)(uptr)ubuf, &info, sizeof(info)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/* USB input diagnostics. ubuf == 0 queries the ABI size.
 *
 * A machine that boots to a desktop but answers no touch, mouse or keyboard
 * has to be diagnosable from the screen alone: this reports what the USB core
 * claimed, how many root ports see a device, and how many HID devices were
 * actually bound, plus the last controller-level note. */
static long sys_usbinfo(u64 ubuf) {
    if (!ubuf) return (long)sizeof(mcube_usb_info_t);

    mcube_usb_info_t info;
    usb_get_info(&info);

    if (copy_to_user((void *)(uptr)ubuf, &info, sizeof(info)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/* ---- M9: AI-native channel ----------------------------------------- */

/* Install a request/response pipe pair as fd 3/4 equivalents (the first two
 * free descriptors) and copy them back to the caller. */
static int ai_install_pair(struct pipe_end *a, struct pipe_end *b, u64 ufds) {
    task_t *t = current_task();
    if (!t) return -ESRCH;

    int fds[2] = { -1, -1 };
    for (int i = 3; i < VFS_MAX_FDS && fds[1] < 0; i++) {
        if (!fd_slot_free(t, i)) continue;
        if (fds[0] < 0) fds[0] = i;
        else fds[1] = i;
    }
    if (fds[1] < 0) return -ENFILE;

    t->pipes[fds[0]] = a;
    t->pipes[fds[1]] = b;

    if (copy_to_user((void *)(uptr)ufds, fds, sizeof(fds)) != 0) {
        fd_close_slot(t, fds[0]);
        fd_close_slot(t, fds[1]);
        return -EFAULT;
    }
    return 0;
}

static long sys_ai_connect(u64 ufds) {
    if (!ufds) return -EINVAL;

    struct pipe_end *req_w = NULL;
    struct pipe_end *resp_r = NULL;
    u32 session = 0;
    int rc = ai_chan_connect(&req_w, &resp_r, &session);
    if (rc != 0) return rc;

    rc = ai_install_pair(req_w, resp_r, ufds);
    if (rc != 0) {
        pipe_end_close(req_w);
        pipe_end_close(resp_r);
        ai_chan_cancel(session);
        return rc;
    }
    return (long)session;
}

static long sys_ai_accept(u64 ufds) {
    if (!ufds) return -EINVAL;

    struct pipe_end *req_r = NULL;
    struct pipe_end *resp_w = NULL;
    u32 client_pid = 0;
    int rc = ai_chan_accept(&req_r, &resp_w, &client_pid);
    if (rc != 0) return rc;

    rc = ai_install_pair(req_r, resp_w, ufds);
    if (rc != 0) {
        pipe_end_close(req_r);
        pipe_end_close(resp_w);
        return rc;
    }
    return (long)client_pid;
}

static long sys_ai_status(u64 ust) {
    if (!ust) return -EINVAL;
    mcube_ai_status_t st;
    ai_chan_status(&st);
    if (copy_to_user((void *)(uptr)ust, &st, sizeof(st)) != 0) return -EFAULT;
    return 0;
}

static long sys_ai_audit(u64 uout, u32 max) {
    if (!uout || max == 0) return -EINVAL;
    if (max > AI_AUDIT_RING) max = AI_AUDIT_RING;

    mcube_ai_audit_t *tmp = kmalloc((usize)(max * sizeof(*tmp)));
    if (!tmp) return -ENOMEM;
    u32 n = ai_audit_read(tmp, max);
    int rc = 0;
    if (n && copy_to_user((void *)(uptr)uout, tmp,
                          (u64)n * sizeof(*tmp)) != 0) {
        rc = -EFAULT;
    }
    kfree(tmp);
    return rc != 0 ? rc : (long)n;
}

static long sys_ai_log(u32 kind, u64 utext) {
    if (!utext) return -EINVAL;
    char text[64];
    int rc = copy_user_str(text, sizeof(text), utext);
    if (rc != 0) return rc;
    return ai_chan_audit(kind, text);
}

void syscall_handler(syscall_frame_t *f) {
    task_t *t = current_task();
    if (t) t->syscalls++;

    long ret;
    switch (f->nr) {
    case SYS_READ:
        ret = sys_read((int)f->rdi, f->rsi, f->rdx);
        break;
    case SYS_WRITE:
        ret = sys_write((int)f->rdi, f->rsi, f->rdx);
        break;
    case SYS_OPEN:
        ret = sys_open(f->rdi, (int)f->rsi);
        break;
    case SYS_CLOSE:
        ret = sys_close((int)f->rdi);
        break;
    case SYS_STAT:
        ret = sys_stat(f->rdi, f->rsi);
        break;
    case SYS_FSTAT:
        ret = sys_fstat((int)f->rdi, f->rsi);
        break;
    case SYS_GETDENTS64:
        ret = sys_getdents64((int)f->rdi, f->rsi, f->rdx);
        break;
    case SYS_SOCKET:
        ret = sys_socket((int)f->rdi, (int)f->rsi, (int)f->rdx);
        break;
    case SYS_BIND:
        ret = sys_bind((int)f->rdi, f->rsi, f->rdx);
        break;
    case SYS_CONNECT:
        ret = sys_connect((int)f->rdi, f->rsi, f->rdx);
        break;
    case SYS_SENDTO:
        ret = sys_sendto((int)f->rdi, f->rsi, f->rdx, f->r8, f->r9);
        break;
    case SYS_RECVFROM:
        ret = sys_recvfrom((int)f->rdi, f->rsi, f->rdx, f->r8, f->r9);
        break;
    case SYS_SETSOCKOPT:
    case SYS_GETSOCKOPT:
        ret = -EOPNOTSUPP;
        break;
    case SYS_MKDIR:
        ret = sys_mkdir(f->rdi);
        break;
    case SYS_UNLINK:
        ret = sys_unlink(f->rdi);
        break;
    case SYS_GETPID:
    case SYS_GETTID:
        ret = t ? (long)t->pid : -ESRCH;
        break;
    case SYS_NANOSLEEP:
        /* Argument is milliseconds for now; clock_nanosleep arrives with the
         * POSIX libc in M7. */
        if ((i64)f->rdi < 0) {
            ret = -EINVAL;
        } else {
            task_sleep_ms(f->rdi ? f->rdi : 1);
            ret = 0;
        }
        break;
    case SYS_YIELD:
        task_yield();
        ret = 0;
        break;
    case SYS_EXIT:
        sys_exit((int)f->rdi);
        __builtin_unreachable();
    case SYS_MMAP:
    case SYS_MUNMAP:
        ret = -ENOSYS;
        break;
    case SYS_BRK:
        ret = sys_brk(f->rdi);
        break;
    case SYS_IOCTL:
        ret = -ENOSYS;
        break;
    case SYS_FORK:
    case SYS_VFORK:
        ret = sys_fork(f);
        break;
    case SYS_EXECVE:
        ret = sys_execve(f->rdi, f->rsi, f->rdx, f);
        break;
    case SYS_SPAWN:
        ret = sys_spawn(f->rdi, f->rsi, f->rdx, f->r10);
        break;
    case SYS_WAIT4:
        ret = sys_wait4((int)f->rdi, f->rsi, (int)f->rdx);
        break;
    case SYS_GETPPID:
        ret = sys_getppid();
        break;
    case SYS_PIPE:
        ret = sys_pipe(f->rdi);
        break;
    case SYS_DUP:
        ret = sys_dup((int)f->rdi);
        break;
    case SYS_DUP2:
        ret = sys_dup2((int)f->rdi, (int)f->rsi);
        break;
    case SYS_CHDIR:
        ret = sys_chdir(f->rdi);
        break;
    case SYS_GETCWD:
        ret = sys_getcwd(f->rdi, f->rsi);
        break;
    case SYS_RMDIR:
        ret = sys_unlink(f->rdi);
        break;
    case SYS_KILL:
        ret = sys_kill((u32)f->rdi, (int)f->rsi);
        break;
    case SYS_FB_INFO:
        ret = sys_fb_info(f->rdi);
        break;
    case SYS_FB_MAP:
        ret = sys_fb_map();
        break;
    case SYS_INPUT_POLL:
        ret = sys_input_poll(f->rdi);
        break;
    case SYS_POLL:
        ret = sys_poll(f->rdi, f->rsi, (i64)f->rdx);
        break;
    case SYS_TIME:
        ret = sys_time(f->rdi);
        break;
    case SYS_TASKINFO:
        ret = sys_taskinfo(f->rdi, f->rsi);
        break;
    case SYS_HWINFO:
        ret = sys_hwinfo(f->rdi, f->rsi);
        break;
    case SYS_POWER:
        ret = sys_power((int)f->rdi);
        break;
    case SYS_DNS:
        ret = sys_dns(f->rdi, f->rsi);
        break;
    case SYS_NETINFO:
        ret = sys_netinfo(f->rdi);
        break;
    case SYS_BATTERY:
        ret = sys_battery(f->rdi);
        break;
    case SYS_USBINFO:
        ret = sys_usbinfo(f->rdi);
        break;
    case SYS_WRITE_NB:
        ret = sys_write_nb((int)f->rdi, f->rsi, f->rdx);
        break;
    case SYS_AI_CONNECT:
        ret = sys_ai_connect(f->rdi);
        break;
    case SYS_AI_ACCEPT:
        ret = sys_ai_accept(f->rdi);
        break;
    case SYS_AI_STATUS:
        ret = sys_ai_status(f->rdi);
        break;
    case SYS_AI_AUDIT:
        ret = sys_ai_audit(f->rdi, (u32)f->rsi);
        break;
    case SYS_AI_LOG:
        ret = sys_ai_log((u32)f->rdi, f->rsi);
        break;
    default:
        /* Win32 bridge: one number per imported entry point (see win32.h). */
        if (f->nr >= SYS_WIN32_BASE && f->nr < SYS_WIN32_BASE + WIN32_COUNT) {
            ret = win32_syscall((u32)(f->nr - SYS_WIN32_BASE), f);
        } else {
            /* Reserved AI endpoints (0x400..0x417) included. */
            ret = -ENOSYS;
        }
        break;
    }
    f->nr = (u64)ret;
}
