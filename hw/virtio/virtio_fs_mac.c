/*
 * virtio-fs-mac: a virtio-fs device whose file server runs inside QEMU, on macOS.
 *
 * The guest's virtiofs driver sends FUSE requests over the virtqueues; this device answers them with the host's
 * own file calls on a shared folder. QEMU's virtiofsd and vhost-user-fs need Linux; this needs neither. Used by
 * Jacket to share the Mac's /Users with its GPU machine at the same path, much faster than 9p for many small
 * files.
 *
 * Coherence with changes made on the Mac (the user's editor): the guest drops its page cache on every open (no
 * FOPEN_KEEP_CACHE), and names and attributes expire after `timeout` seconds (default 1).
 *
 *   -device virtio-fs-mac-pci,path=/Users,tag=macfs      (guest: mount -t virtiofs macfs /Users)
 *
 * reserve=<name>: that name at the top of the share is the guest's own, not the Mac's: it shows as an empty
 * folder (a fresh one of QEMU's) the guest mounts its own files on, and the Mac's entry of that name is not
 * shown. Jacket shares the Mac's /Volumes with reserve=Jacket: the Mac's drives at their own paths in the guest,
 * while /Volumes/Jacket stays the guest's own disk (which the Mac sees as /Volumes/Jacket).
 *
 * Requests are handled one at a time, in the main loop. Not handled (answered ENOSYS, which the guest copes
 * with): extended attributes, locks, fallocate, lseek, copy_file_range, ioctl, poll, DAX.
 *
 * Copyright (c) 2026 Sebula Bilisim Teknolojileri Ltd. Sti.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/iov.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-pci.h"
#include "standard-headers/linux/virtio_fs.h"
#include "standard-headers/linux/fuse.h"
#include <dirent.h>
#include <sys/mount.h>
#include <sys/statvfs.h>

#define TYPE_VIRTIO_FS_MAC "virtio-fs-mac"
OBJECT_DECLARE_SIMPLE_TYPE(VirtIOFSMac, VIRTIO_FS_MAC)

typedef struct FSNode {
    uint64_t id;
    char *path;          /* host path (the latest name it was looked up by) */
    uint64_t nlookup;
    uint64_t ino;        /* host inode: one node per file, so hard links share it */
} FSNode;

typedef struct FSHandle {
    int fd;              /* files */
    struct dirent **ents; int nents;   /* directories: read at open */
    char *dirpath;
} FSHandle;

struct VirtIOFSMac {
    VirtIODevice parent_obj;
    char *path, *tag, *reserve;
    char *reserve_dir;   /* the empty folder the reserved name shows */
    uint32_t timeout;
    VirtQueue *hiprio, *req;
    GHashTable *nodes;   /* id -> FSNode */
    GHashTable *bypath;  /* path -> FSNode */
    GHashTable *byino;   /* host inode -> FSNode */
    uint64_t next_node;
    GHashTable *handles; /* fh -> FSHandle */
    uint64_t next_fh;
};

/* macOS errno -> Linux errno (the rest are the same numbers). */
static int lx_errno(int e)
{
    switch (e) {
    case EAGAIN: return 11;
    case EDEADLK: return 35;
    case ENAMETOOLONG: return 36;
    case ENOLCK: return 37;
    case ENOSYS: return 38;
    case ENOTEMPTY: return 39;
    case ELOOP: return 40;
    case ENOTSUP: return 95;
    case EOPNOTSUPP: return 95;
    case ETIMEDOUT: return 110;
    case EDQUOT: return 122;
    case ESTALE: return 116;
    case EOVERFLOW: return 75;
    case EILSEQ: return 84;
    default: return e < 35 ? e : 5;   /* 1..34 are the same; anything else: EIO */
    }
}

/* Linux open flags -> macOS. */
static int mac_oflags(uint32_t f)
{
    int o = f & 3;                           /* O_RDONLY/O_WRONLY/O_RDWR: same */
    if (f & 0100) o |= O_CREAT;
    if (f & 0200) o |= O_EXCL;
    if (f & 01000) o |= O_TRUNC;
    if (f & 02000) o |= O_APPEND;
    if (f & 04000) o |= O_NONBLOCK;
    if (f & 0200000) o |= O_DIRECTORY;
    if (f & 0400000) o |= O_NOFOLLOW;
    return o | O_CLOEXEC;
}

static void fill_attr(struct fuse_attr *a, const struct stat *st)
{
    memset(a, 0, sizeof(*a));
    a->ino = st->st_ino;
    a->size = st->st_size;
    a->blocks = st->st_blocks;
    a->atime = st->st_atimespec.tv_sec;  a->atimensec = st->st_atimespec.tv_nsec;
    a->mtime = st->st_mtimespec.tv_sec;  a->mtimensec = st->st_mtimespec.tv_nsec;
    a->ctime = st->st_ctimespec.tv_sec;  a->ctimensec = st->st_ctimespec.tv_nsec;
    a->mode = st->st_mode;               /* type and permission bits are the same on both */
    a->nlink = st->st_nlink;
    a->uid = st->st_uid;
    a->gid = st->st_gid;
    a->rdev = st->st_rdev;
    a->blksize = st->st_blksize;
}

static FSNode *node_get(VirtIOFSMac *s, uint64_t id)
{
    return g_hash_table_lookup(s->nodes, &id);
}

/* The node for a file (by its host inode), made on first use; each lookup reply counts one reference. Another
 * name of the same file (a hard link) gets the same node, which then goes by the latest name. */
static FSNode *node_for(VirtIOFSMac *s, const char *path, uint64_t ino)
{
    FSNode *n = g_hash_table_lookup(s->byino, &ino);
    if (n && strcmp(n->path, path)) {
        if (g_hash_table_lookup(s->bypath, n->path) == n) {
            g_hash_table_remove(s->bypath, n->path);
        }
        g_free(n->path);
        n->path = g_strdup(path);
        g_hash_table_replace(s->bypath, n->path, n);
    }
    if (!n) {
        n = g_new0(FSNode, 1);
        n->id = s->next_node++;
        n->ino = ino;
        n->path = g_strdup(path);
        g_hash_table_insert(s->nodes, &n->id, n);
        g_hash_table_replace(s->bypath, n->path, n);
        g_hash_table_replace(s->byino, &n->ino, n);
    }
    return n;
}

static void node_forget(VirtIOFSMac *s, uint64_t id, uint64_t n)
{
    FSNode *node = node_get(s, id);
    if (!node || id == FUSE_ROOT_ID) {
        return;
    }
    node->nlookup = node->nlookup > n ? node->nlookup - n : 0;
    if (!node->nlookup) {
        if (g_hash_table_lookup(s->bypath, node->path) == node) {
            g_hash_table_remove(s->bypath, node->path);
        }
        if (g_hash_table_lookup(s->byino, &node->ino) == node) {
            g_hash_table_remove(s->byino, &node->ino);
        }
        g_hash_table_remove(s->nodes, &id);   /* frees node */
    }
}

/* After a rename, nodes under the old path move with it. */
static void nodes_renamed(VirtIOFSMac *s, const char *from, const char *to)
{
    size_t fl = strlen(from);
    GHashTableIter it;
    gpointer k, v;
    GPtrArray *moved = g_ptr_array_new();
    g_hash_table_iter_init(&it, s->nodes);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        FSNode *n = v;
        if (!strncmp(n->path, from, fl) && (n->path[fl] == 0 || n->path[fl] == '/')) {
            g_ptr_array_add(moved, n);
        }
    }
    for (guint i = 0; i < moved->len; i++) {
        FSNode *n = moved->pdata[i];
        if (g_hash_table_lookup(s->bypath, n->path) == n) {
            g_hash_table_remove(s->bypath, n->path);
        }
        char *np = g_strconcat(to, n->path + fl, NULL);
        g_free(n->path);
        n->path = np;
        FSNode *old = g_hash_table_lookup(s->bypath, np);
        if (old && old != n) {
            g_hash_table_remove(s->bypath, np);   /* the replaced target's node keeps its id, loses its name */
        }
        g_hash_table_insert(s->bypath, n->path, n);
    }
    g_ptr_array_free(moved, true);
}

static void free_node(gpointer p)
{
    FSNode *n = p;
    g_free(n->path);
    g_free(n);
}

static void free_handle(gpointer p)
{
    FSHandle *h = p;
    if (h->fd >= 0) {
        close(h->fd);
    }
    for (int i = 0; i < h->nents; i++) {
        free(h->ents[i]);
    }
    free(h->ents);
    g_free(h->dirpath);
    g_free(h);
}

static char *child(VirtIOFSMac *s, FSNode *dir, const char *name)
{
    if (s->reserve_dir && dir->id == FUSE_ROOT_ID && !strcmp(name, s->reserve)) {
        return g_strdup(s->reserve_dir);
    }
    return g_build_filename(dir->path, name, NULL);
}

/* An entry reply for a path that exists now. */
static int entry_for(VirtIOFSMac *s, const char *path, struct fuse_entry_out *e)
{
    struct stat st;
    if (lstat(path, &st) < 0) {
        return -lx_errno(errno);
    }
    FSNode *n = node_for(s, path, st.st_ino);
    n->nlookup++;
    memset(e, 0, sizeof(*e));
    e->nodeid = n->id;
    e->entry_valid = e->attr_valid = s->timeout;
    fill_attr(&e->attr, &st);
    return 0;
}

static uint8_t dtype(const struct dirent *d)
{
    return d->d_type;   /* DT_* values are the same on both */
}

/* One request: `in` (after the header) of `inlen` bytes; the reply body goes to `out`, its length to *outlen.
 * Returns 0 or a negative Linux errno; 1 means no reply at all (forget). */
static int handle(VirtIOFSMac *s, struct fuse_in_header *h, const void *in, size_t inlen,
                  void **out, size_t *outlen)
{
    FSNode *node = node_get(s, h->nodeid);
    *out = NULL;
    *outlen = 0;
#define REPLY(type) type *r = g_new0(type, 1); *out = r; *outlen = sizeof(type)
#define NEED(type) if (inlen < sizeof(type)) return -22; const type *a = in

    switch (h->opcode) {
    case FUSE_INIT: {
        NEED(struct fuse_init_in);
        REPLY(struct fuse_init_out);
        r->major = FUSE_KERNEL_VERSION;
        r->minor = MIN(a->minor, 31);
        r->max_readahead = a->max_readahead;
        r->max_write = 1 << 20;
        r->flags = FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_MAX_PAGES | FUSE_ATOMIC_O_TRUNC;
        r->flags &= a->flags;
        r->max_pages = 256;
        r->time_gran = 1;
        r->max_background = 64;
        r->congestion_threshold = 48;
        return 0;
    }
    case FUSE_DESTROY:
        return 0;
    case FUSE_FORGET: {
        NEED(struct fuse_forget_in);
        node_forget(s, h->nodeid, a->nlookup);
        return 1;
    }
    case FUSE_BATCH_FORGET: {
        NEED(struct fuse_batch_forget_in);
        const struct fuse_forget_one *f = (const void *)(a + 1);
        for (uint32_t i = 0; i < a->count && (const char *)(f + i + 1) <= (const char *)in + inlen; i++) {
            node_forget(s, f[i].nodeid, f[i].nlookup);
        }
        return 1;
    }
    case FUSE_INTERRUPT:
        return 1;
    }

    if (!node) {
        return -116;   /* ESTALE */
    }

    switch (h->opcode) {
    case FUSE_LOOKUP: {
        g_autofree char *p = child(s, node, in);
        REPLY(struct fuse_entry_out);
        return entry_for(s, p, r);
    }
    case FUSE_GETATTR: {
        struct stat st;
        if (lstat(node->path, &st) < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_attr_out);
        r->attr_valid = s->timeout;
        fill_attr(&r->attr, &st);
        return 0;
    }
    case FUSE_SETATTR: {
        NEED(struct fuse_setattr_in);
        FSHandle *fh = (a->valid & FATTR_FH) ? g_hash_table_lookup(s->handles, &a->fh) : NULL;
        if (a->valid & FATTR_MODE) {
            if (chmod(node->path, a->mode & 07777) < 0) {
                return -lx_errno(errno);
            }
        }
        if (a->valid & FATTR_SIZE) {
            int rc = fh && fh->fd >= 0 ? ftruncate(fh->fd, a->size) : truncate(node->path, a->size);
            if (rc < 0) {
                return -lx_errno(errno);
            }
        }
        if (a->valid & (FATTR_ATIME | FATTR_MTIME)) {
            struct timespec ts[2] = { { 0, UTIME_OMIT }, { 0, UTIME_OMIT } };
            if (a->valid & FATTR_ATIME) {
                ts[0] = (a->valid & FATTR_ATIME_NOW) ? (struct timespec){ 0, UTIME_NOW }
                                                     : (struct timespec){ a->atime, a->atimensec };
            }
            if (a->valid & FATTR_MTIME) {
                ts[1] = (a->valid & FATTR_MTIME_NOW) ? (struct timespec){ 0, UTIME_NOW }
                                                     : (struct timespec){ a->mtime, a->mtimensec };
            }
            if (utimensat(AT_FDCWD, node->path, ts, AT_SYMLINK_NOFOLLOW) < 0) {
                return -lx_errno(errno);
            }
        }
        /* uid/gid: files on the Mac stay owned by the Mac user; accepted and ignored. */
        struct stat st;
        if (lstat(node->path, &st) < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_attr_out);
        r->attr_valid = s->timeout;
        fill_attr(&r->attr, &st);
        return 0;
    }
    case FUSE_READLINK: {
        char buf[PATH_MAX];
        ssize_t n = readlink(node->path, buf, sizeof(buf));
        if (n < 0) {
            return -lx_errno(errno);
        }
        *out = g_memdup2(buf, n);
        *outlen = n;
        return 0;
    }
    case FUSE_SYMLINK: {
        const char *name = in, *target = name + strlen(name) + 1;
        g_autofree char *p = child(s, node, name);
        if (symlink(target, p) < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_entry_out);
        return entry_for(s, p, r);
    }
    case FUSE_MKNOD: {
        NEED(struct fuse_mknod_in);
        g_autofree char *p = child(s, node, (const char *)(a + 1));
        int rc = S_ISREG(a->mode) ? (close(open(p, O_CREAT | O_EXCL | O_WRONLY, a->mode & 07777)) , 0)
               : S_ISFIFO(a->mode) ? mkfifo(p, a->mode & 07777) : (errno = EPERM, -1);
        if (rc < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_entry_out);
        return entry_for(s, p, r);
    }
    case FUSE_MKDIR: {
        NEED(struct fuse_mkdir_in);
        g_autofree char *p = child(s, node, (const char *)(a + 1));
        if (mkdir(p, a->mode & 07777) < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_entry_out);
        return entry_for(s, p, r);
    }
    case FUSE_UNLINK: {
        g_autofree char *p = child(s, node, in);
        return unlink(p) < 0 ? -lx_errno(errno) : 0;
    }
    case FUSE_RMDIR: {
        g_autofree char *p = child(s, node, in);
        return rmdir(p) < 0 ? -lx_errno(errno) : 0;
    }
    case FUSE_RENAME:
    case FUSE_RENAME2: {
        uint64_t newdir;
        uint32_t flags = 0;
        const char *names;
        if (h->opcode == FUSE_RENAME) {
            NEED(struct fuse_rename_in);
            newdir = a->newdir;
            names = (const char *)(a + 1);
        } else {
            NEED(struct fuse_rename2_in);
            newdir = a->newdir;
            flags = a->flags;
            names = (const char *)(a + 1);
        }
        FSNode *nd = node_get(s, newdir);
        if (!nd) {
            return -116;
        }
        g_autofree char *from = child(s, node, names);
        g_autofree char *to = child(s, nd, names + strlen(names) + 1);
        unsigned mflags = (flags & 1 ? RENAME_EXCL : 0) | (flags & 2 ? RENAME_SWAP : 0);
        if ((flags & 4) || renamex_np(from, to, mflags) < 0) {   /* 4: RENAME_WHITEOUT */
            return (flags & 4) ? -22 : -lx_errno(errno);
        }
        nodes_renamed(s, from, to);
        return 0;
    }
    case FUSE_LINK: {
        NEED(struct fuse_link_in);
        FSNode *old = node_get(s, a->oldnodeid);
        if (!old) {
            return -116;
        }
        g_autofree char *p = child(s, node, (const char *)(a + 1));
        if (link(old->path, p) < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_entry_out);
        return entry_for(s, p, r);
    }
    case FUSE_OPEN:
    case FUSE_CREATE: {
        int fd;
        g_autofree char *p = NULL;
        if (h->opcode == FUSE_OPEN) {
            NEED(struct fuse_open_in);
            fd = open(node->path, mac_oflags(a->flags & ~(0100 | 0200)));
        } else {
            NEED(struct fuse_create_in);
            p = child(s, node, (const char *)(a + 1));
            fd = open(p, mac_oflags(a->flags) | O_CREAT, a->mode & 07777 & ~a->umask);
        }
        if (fd < 0) {
            return -lx_errno(errno);
        }
        FSHandle *fh = g_new0(FSHandle, 1);
        fh->fd = fd;
        uint64_t id = s->next_fh++;
        g_hash_table_insert(s->handles, g_memdup2(&id, sizeof(id)), fh);
        if (h->opcode == FUSE_OPEN) {
            REPLY(struct fuse_open_out);
            r->fh = id;    /* no FOPEN_KEEP_CACHE: the guest re-reads after each open (Mac edits) */
            return 0;
        }
        struct { struct fuse_entry_out e; struct fuse_open_out o; } *r = g_new0(typeof(*r), 1);
        *out = r;
        *outlen = sizeof(*r);
        int rc = entry_for(s, p, &r->e);
        r->o.fh = id;
        return rc;
    }
    case FUSE_READ: {
        NEED(struct fuse_read_in);
        FSHandle *fh = g_hash_table_lookup(s->handles, &a->fh);
        if (!fh || fh->fd < 0) {
            return -9;
        }
        void *buf = g_malloc(a->size ? a->size : 1);
        ssize_t n = pread(fh->fd, buf, a->size, a->offset);
        if (n < 0) {
            g_free(buf);
            return -lx_errno(errno);
        }
        *out = buf;
        *outlen = n;
        return 0;
    }
    case FUSE_WRITE: {
        NEED(struct fuse_write_in);
        FSHandle *fh = g_hash_table_lookup(s->handles, &a->fh);
        if (!fh || fh->fd < 0 || inlen < sizeof(*a) + a->size) {
            return fh ? -22 : -9;
        }
        ssize_t n = pwrite(fh->fd, a + 1, a->size, a->offset);
        if (n < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_write_out);
        r->size = n;
        return 0;
    }
    case FUSE_FLUSH:
        return 0;
    case FUSE_FSYNC:
    case FUSE_FSYNCDIR: {
        NEED(struct fuse_fsync_in);
        FSHandle *fh = g_hash_table_lookup(s->handles, &a->fh);
        return fh && fh->fd >= 0 && fsync(fh->fd) < 0 ? -lx_errno(errno) : 0;
    }
    case FUSE_RELEASE:
    case FUSE_RELEASEDIR: {
        NEED(struct fuse_release_in);
        g_hash_table_remove(s->handles, &a->fh);
        return 0;
    }
    case FUSE_OPENDIR: {
        FSHandle *fh = g_new0(FSHandle, 1);
        fh->fd = -1;
        fh->nents = scandir(node->path, &fh->ents, NULL, NULL);
        if (fh->nents < 0) {
            int e = errno;
            g_free(fh);
            return -lx_errno(e);
        }
        if (s->reserve_dir && node->id == FUSE_ROOT_ID) {
            /* The Mac's entry of the reserved name left out; the guest's own (the empty folder) in its place. */
            int k = 0;
            for (int i = 0; i < fh->nents; i++) {
                if (!strcmp(fh->ents[i]->d_name, s->reserve)) {
                    free(fh->ents[i]);
                } else {
                    fh->ents[k++] = fh->ents[i];
                }
            }
            struct stat st;
            struct dirent *d = calloc(1, sizeof(*d));
            if (d && lstat(s->reserve_dir, &st) == 0) {
                g_strlcpy(d->d_name, s->reserve, sizeof(d->d_name));
                d->d_type = DT_DIR;
                d->d_ino = st.st_ino;
                fh->ents = realloc(fh->ents, (k + 1) * sizeof(*fh->ents));
                fh->ents[k++] = d;
            } else {
                free(d);
            }
            fh->nents = k;
        }
        fh->dirpath = g_strdup(node->path);
        uint64_t id = s->next_fh++;
        g_hash_table_insert(s->handles, g_memdup2(&id, sizeof(id)), fh);
        REPLY(struct fuse_open_out);
        r->fh = id;
        return 0;
    }
    case FUSE_READDIR: {
        NEED(struct fuse_read_in);
        FSHandle *fh = g_hash_table_lookup(s->handles, &a->fh);
        if (!fh || fh->fd >= 0) {
            return -9;
        }
        char *buf = g_malloc0(a->size ? a->size : 1);
        size_t used = 0;
        for (uint64_t i = a->offset; i < (uint64_t)fh->nents; i++) {
            struct dirent *d = fh->ents[i];
            size_t nl = strlen(d->d_name);
            size_t len = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + nl);
            if (used + len > a->size) {
                break;
            }
            struct fuse_dirent *fd = (void *)(buf + used);
            fd->ino = d->d_ino;
            fd->off = i + 1;
            fd->namelen = nl;
            fd->type = dtype(d);
            memcpy(fd->name, d->d_name, nl);
            used += len;
        }
        *out = buf;
        *outlen = used;
        return 0;
    }
    case FUSE_STATFS: {
        struct statvfs v;
        if (statvfs(node->path, &v) < 0) {
            return -lx_errno(errno);
        }
        REPLY(struct fuse_statfs_out);
        r->st.blocks = v.f_blocks;
        r->st.bfree = v.f_bfree;
        r->st.bavail = v.f_bavail;
        r->st.files = v.f_files;
        r->st.ffree = v.f_ffree;
        r->st.bsize = v.f_bsize;
        r->st.frsize = v.f_frsize;
        r->st.namelen = 255;
        return 0;
    }
    case FUSE_ACCESS: {
        NEED(struct fuse_access_in);
        return access(node->path, a->mask & 7) < 0 ? -lx_errno(errno) : 0;
    }
    case FUSE_SYNCFS:
        return 0;
    default:
        return -38;   /* ENOSYS */
    }
#undef REPLY
#undef NEED
}

static void handle_queue(VirtIODevice *vdev, VirtQueue *vq)
{
    VirtIOFSMac *s = VIRTIO_FS_MAC(vdev);
    VirtQueueElement *el;
    bool any = false;

    while ((el = virtqueue_pop(vq, sizeof(VirtQueueElement)))) {
        size_t inlen = iov_size(el->out_sg, el->out_num);
        g_autofree char *req = g_malloc(inlen + 1);
        iov_to_buf(el->out_sg, el->out_num, 0, req, inlen);
        req[inlen] = 0;
        size_t replied = 0;
        if (inlen >= sizeof(struct fuse_in_header)) {
            struct fuse_in_header *h = (void *)req;
            void *body = NULL;
            size_t bodylen = 0;
            int rc = handle(s, h, req + sizeof(*h), MIN(inlen, h->len) - sizeof(*h), &body, &bodylen);
            if (rc != 1) {
                struct fuse_out_header oh = {
                    .len = sizeof(oh) + (rc < 0 ? 0 : bodylen),
                    .error = rc < 0 ? rc : 0,
                    .unique = h->unique,
                };
                replied = iov_from_buf(el->in_sg, el->in_num, 0, &oh, sizeof(oh));
                if (rc == 0 && bodylen) {
                    replied += iov_from_buf(el->in_sg, el->in_num, sizeof(oh), body, bodylen);
                }
            }
            g_free(body);
        }
        virtqueue_push(vq, el, replied);
        g_free(el);
        any = true;
    }
    if (any) {
        virtio_notify(vdev, vq);
    }
}

static void fs_get_config(VirtIODevice *vdev, uint8_t *config)
{
    VirtIOFSMac *s = VIRTIO_FS_MAC(vdev);
    struct virtio_fs_config c = { 0 };
    strncpy((char *)c.tag, s->tag, sizeof(c.tag));
    c.num_request_queues = cpu_to_le32(1);
    memcpy(config, &c, sizeof(c));
}

static uint64_t fs_get_features(VirtIODevice *vdev, uint64_t f, Error **errp)
{
    return f;
}

static void fs_realize(DeviceState *dev, Error **errp)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOFSMac *s = VIRTIO_FS_MAC(dev);
    struct stat st;

    if (!s->path || stat(s->path, &st) < 0 || !S_ISDIR(st.st_mode)) {
        error_setg(errp, "virtio-fs-mac: path must be a folder");
        return;
    }
    if (!s->tag || !*s->tag || strlen(s->tag) > 36) {
        error_setg(errp, "virtio-fs-mac: tag of 1 to 36 characters needed");
        return;
    }
    if (s->reserve && *s->reserve) {
        if (strchr(s->reserve, '/') || !strcmp(s->reserve, ".") || !strcmp(s->reserve, "..")) {
            error_setg(errp, "virtio-fs-mac: reserve is one name, not a path");
            return;
        }
        s->reserve_dir = g_dir_make_tmp("jacket-fs-XXXXXX", NULL);
        if (!s->reserve_dir) {
            error_setg(errp, "virtio-fs-mac: no folder for the reserved name");
            return;
        }
    }
    virtio_init(vdev, VIRTIO_ID_FS, sizeof(struct virtio_fs_config));
    s->hiprio = virtio_add_queue(vdev, 128, handle_queue);
    s->req = virtio_add_queue(vdev, 1024, handle_queue);
    s->nodes = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, free_node);
    s->bypath = g_hash_table_new(g_str_hash, g_str_equal);
    s->byino = g_hash_table_new(g_int64_hash, g_int64_equal);
    s->handles = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, free_handle);
    FSNode *root = g_new0(FSNode, 1);
    root->id = FUSE_ROOT_ID;
    root->path = g_strdup(s->path);
    root->nlookup = 1;
    root->ino = st.st_ino;
    g_hash_table_insert(s->byino, &root->ino, root);
    g_hash_table_insert(s->nodes, &root->id, root);
    g_hash_table_insert(s->bypath, root->path, root);
    s->next_node = FUSE_ROOT_ID + 1;
    s->next_fh = 1;
}

static void fs_unrealize(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOFSMac *s = VIRTIO_FS_MAC(dev);
    g_hash_table_destroy(s->handles);
    g_hash_table_destroy(s->bypath);
    g_hash_table_destroy(s->byino);
    g_hash_table_destroy(s->nodes);
    virtio_delete_queue(s->hiprio);
    virtio_delete_queue(s->req);
    virtio_cleanup(vdev);
    if (s->reserve_dir) {
        rmdir(s->reserve_dir);
        g_free(s->reserve_dir);
    }
}

static const Property fs_properties[] = {
    DEFINE_PROP_STRING("path", VirtIOFSMac, path),
    DEFINE_PROP_STRING("tag", VirtIOFSMac, tag),
    DEFINE_PROP_STRING("reserve", VirtIOFSMac, reserve),
    DEFINE_PROP_UINT32("timeout", VirtIOFSMac, timeout, 1),
};

static void fs_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);
    device_class_set_props(dc, fs_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    dc->user_creatable = true;
    vdc->realize = fs_realize;
    vdc->unrealize = fs_unrealize;
    vdc->get_features = fs_get_features;
    vdc->get_config = fs_get_config;
}

static const TypeInfo fs_info = {
    .name = TYPE_VIRTIO_FS_MAC,
    .parent = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(VirtIOFSMac),
    .class_init = fs_class_init,
};

/* PCI */

typedef struct VirtIOFSMacPCI {
    VirtIOPCIProxy parent_obj;
    VirtIOFSMac vdev;
} VirtIOFSMacPCI;

#define TYPE_VIRTIO_FS_MAC_PCI "virtio-fs-mac-pci-base"
DECLARE_INSTANCE_CHECKER(VirtIOFSMacPCI, VIRTIO_FS_MAC_PCI, TYPE_VIRTIO_FS_MAC_PCI)

static void fs_pci_realize(VirtIOPCIProxy *vpci_dev, Error **errp)
{
    VirtIOFSMacPCI *dev = VIRTIO_FS_MAC_PCI(vpci_dev);
    if (vpci_dev->nvectors == DEV_NVECTORS_UNSPECIFIED) {
        vpci_dev->nvectors = 3;   /* config, hiprio, one request queue */
    }
    qdev_realize(DEVICE(&dev->vdev), BUS(&vpci_dev->bus), errp);
}

static void fs_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioPCIClass *k = VIRTIO_PCI_CLASS(klass);
    PCIDeviceClass *pk = PCI_DEVICE_CLASS(klass);
    k->realize = fs_pci_realize;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    pk->vendor_id = PCI_VENDOR_ID_REDHAT_QUMRANET;
    pk->device_id = 0;
    pk->revision = 0;
    pk->class_id = PCI_CLASS_STORAGE_OTHER;
}

static void fs_pci_instance_init(Object *obj)
{
    VirtIOFSMacPCI *dev = VIRTIO_FS_MAC_PCI(obj);
    virtio_instance_init_common(obj, &dev->vdev, sizeof(dev->vdev), TYPE_VIRTIO_FS_MAC);
}

static const VirtioPCIDeviceTypeInfo fs_pci_info = {
    .base_name = TYPE_VIRTIO_FS_MAC_PCI,
    .non_transitional_name = "virtio-fs-mac-pci",
    .instance_size = sizeof(VirtIOFSMacPCI),
    .instance_init = fs_pci_instance_init,
    .class_init = fs_pci_class_init,
};

static void fs_register(void)
{
    type_register_static(&fs_info);
    virtio_pci_types_register(&fs_pci_info);
}

type_init(fs_register)
