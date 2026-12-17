#include "mmap_cache.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include "file_path.h"
static SRWLOCK g_mmap_lock = SRWLOCK_INIT;
#define LOCK_MMAP()   AcquireSRWLockExclusive(&g_mmap_lock)
#define UNLOCK_MMAP() ReleaseSRWLockExclusive(&g_mmap_lock)
#else
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
static pthread_mutex_t g_mmap_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK_MMAP()   pthread_mutex_lock(&g_mmap_lock)
#define UNLOCK_MMAP() pthread_mutex_unlock(&g_mmap_lock)
#endif

static SpiceMmapEntry *g_mmap_head = NULL;

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static inline int file_id_equal(const SpiceFileId *a, const SpiceFileId *b,
                                const char *path_a, const char *path_b) {
    if (a->dev != b->dev ||
        a->ino != b->ino ||
        a->size != b->size ||
        a->mtime_sec != b->mtime_sec ||
        a->mtime_nsec != b->mtime_nsec) {
        return 0;
    }
#ifdef _WIN32
    /* Some Windows filesystems report zero file index; fall back to path tiebreaker. */
    if (a->ino == 0 && path_a && path_b) {
        return strcmp(path_a, path_b) == 0;
    }
#else
    (void)path_a;
    (void)path_b;
#endif
    return 1;
}

#ifndef _WIN32
static inline void fill_file_id_stat(const struct stat *st, SpiceFileId *fid) {
    fid->dev = (uint64_t)st->st_dev;
    fid->ino = (uint64_t)st->st_ino;
    fid->size = (uint64_t)st->st_size;
#if defined(__APPLE__)
    fid->mtime_sec = (int64_t)st->st_mtimespec.tv_sec;
    fid->mtime_nsec = (int64_t)st->st_mtimespec.tv_nsec;
#else
    fid->mtime_sec = (int64_t)st->st_mtim.tv_sec;
    fid->mtime_nsec = (int64_t)st->st_mtim.tv_nsec;
#endif
}
#endif

static void unmap_entry_backing(const SpiceMmapEntry *e) {
#ifdef _WIN32
    if (e->data) UnmapViewOfFile(e->data);
    if (e->map_handle) CloseHandle(e->map_handle);
    if (e->file_handle) CloseHandle(e->file_handle);
#else
    if (e->data) munmap((void *)e->data, e->size);
#endif
}

SpiceMmapEntry *spice_mmap_acquire(const char *path) {
    if (!path || !*path) return NULL;

    SpiceMmapEntry backing;
    memset(&backing, 0, sizeof(backing));

#ifdef _WIN32
    wchar_t wide[SCTX_PATH_CAP];
    if (!sctx_wide_path(path, wide)) return NULL;
    HANDLE fh = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return NULL;

    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(fh, &info)) {
        CloseHandle(fh);
        return NULL;
    }
    backing.fid.dev = (uint64_t)info.dwVolumeSerialNumber;
    backing.fid.ino = ((uint64_t)info.nFileIndexHigh << 32) | (uint64_t)info.nFileIndexLow;
    backing.fid.size = ((uint64_t)info.nFileSizeHigh << 32) | (uint64_t)info.nFileSizeLow;
    backing.fid.mtime_sec = ((int64_t)info.ftLastWriteTime.dwHighDateTime << 32) |
                            (int64_t)info.ftLastWriteTime.dwLowDateTime;
    backing.fid.mtime_nsec = 0;
    backing.size = (size_t)backing.fid.size;

    LOCK_MMAP();
    for (SpiceMmapEntry *e = g_mmap_head; e != NULL; e = e->next) {
        if (file_id_equal(&e->fid, &backing.fid, e->path, path)) {
            e->refcount++;
            UNLOCK_MMAP();
            CloseHandle(fh);
            return e;
        }
    }
    UNLOCK_MMAP();

    HANDLE mh = NULL;
    if (backing.size > 0) {
        mh = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
        if (!mh) { CloseHandle(fh); return NULL; }
        backing.data = (const unsigned char *)MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0);
        if (!backing.data) { CloseHandle(mh); CloseHandle(fh); return NULL; }
    }
    backing.file_handle = fh;
    backing.map_handle = mh;
#else
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return NULL;
    fill_file_id_stat(&st, &backing.fid);

    LOCK_MMAP();
    for (SpiceMmapEntry *e = g_mmap_head; e != NULL; e = e->next) {
        if (file_id_equal(&e->fid, &backing.fid, e->path, path)) {
            e->refcount++;
            UNLOCK_MMAP();
            return e;
        }
    }
    UNLOCK_MMAP();

    /* Map outside the lock to avoid blocking other threads on filesystem I/O. */
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st2;
    if (fstat(fd, &st2) != 0 || !S_ISREG(st2.st_mode) || st2.st_size < 0) {
        close(fd);
        return NULL;
    }
    fill_file_id_stat(&st2, &backing.fid);
    backing.size = (size_t)st2.st_size;
    if (backing.size > 0) {
        void *p = mmap(NULL, backing.size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (p == MAP_FAILED) return NULL;
        backing.data = (const unsigned char *)p;
    } else {
        close(fd);
    }
#endif

    SpiceMmapEntry *entry = (SpiceMmapEntry *)calloc(1, sizeof(*entry));
    if (!entry) {
        unmap_entry_backing(&backing);
        return NULL;
    }
    *entry = backing;
    entry->path = dup_str(path);
    if (!entry->path) {
        unmap_entry_backing(entry);
        free(entry);
        return NULL;
    }
    entry->refcount = 1;

    LOCK_MMAP();
    /* Re-check in case another thread raced us to map the same file identity. */
    for (SpiceMmapEntry *e = g_mmap_head; e != NULL; e = e->next) {
        if (file_id_equal(&e->fid, &entry->fid, e->path, path)) {
            e->refcount++;
            UNLOCK_MMAP();
            unmap_entry_backing(entry);
            free(entry->path);
            free(entry);
            return e;
        }
    }
    entry->next = g_mmap_head;
    g_mmap_head = entry;
    UNLOCK_MMAP();
    return entry;
}

SpiceMmapEntry *spice_mmap_retain(SpiceMmapEntry *entry) {
    if (!entry) return NULL;
    LOCK_MMAP();
    entry->refcount++;
    UNLOCK_MMAP();
    return entry;
}

void spice_mmap_release(SpiceMmapEntry *entry) {
    if (!entry) return;
    int should_free = 0;

    LOCK_MMAP();
    if (entry->refcount > 0) {
        entry->refcount--;
        if (entry->refcount == 0) {
            SpiceMmapEntry **pp = &g_mmap_head;
            while (*pp) {
                if (*pp == entry) {
                    *pp = entry->next;
                    should_free = 1;
                    break;
                }
                pp = &(*pp)->next;
            }
        }
    }
    UNLOCK_MMAP();

    if (should_free) {
        unmap_entry_backing(entry);
        free(entry->path);
        free(entry);
    }
}
