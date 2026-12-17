#ifndef SPICE_CTX_MMAP_CACHE_H
#define SPICE_CTX_MMAP_CACHE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    int64_t  mtime_sec;
    int64_t  mtime_nsec;
} SpiceFileId;

/* Immutable, refcounted read-only mmap view of a binary kernel file.
 * Keyed on (dev, ino, size, mtime) so atomic kernel replacements (rename) at the
 * same path map the new file while existing contexts safely finish on the old
 * map. Once acquired, `data` and `size` are read-only and accessed lock-free.
 *
 * Contract: callers/operators must replace loaded binary kernels atomically
 * (write temp file + rename), never truncate or overwrite them in place, as
 * in-place truncation of a mapped inode can trigger SIGBUS.
 */
typedef struct SpiceMmapEntry {
    char *path;
    SpiceFileId fid;
    const unsigned char *data;
    size_t size;
    size_t refcount;
#ifdef _WIN32
    void *file_handle;
    void *map_handle;
#endif
    struct SpiceMmapEntry *next;
} SpiceMmapEntry;

SpiceMmapEntry *spice_mmap_acquire(const char *path);
SpiceMmapEntry *spice_mmap_retain(SpiceMmapEntry *entry);
void            spice_mmap_release(SpiceMmapEntry *entry);

#endif /* SPICE_CTX_MMAP_CACHE_H */
