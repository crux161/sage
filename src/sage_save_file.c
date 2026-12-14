/* SPDX-License-Identifier: Apache-2.0 */
#define _DARWIN_C_SOURCE 1
#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 200809L
#include "sage/sage_save.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#endif
struct SageSaveFile {
    SageAllocator a;
    char *root;
#ifdef _WIN32
    HANDLE lock;
#else
    int lock;
#endif
};
static char *path(SageSaveFile *f, const char *name) {
    size_t a = strlen(f->root), b = strlen(name);
    char *p = (char *)sage_alloc(&f->a, a + b + 2);
    if (p) {
        memcpy(p, f->root, a);
        p[a] = '/';
        memcpy(p + a + 1, name, b + 1);
    }
    return p;
}
static SageResult rd(void *user, uint32_t slot, uint8_t *data, size_t cap, size_t *size) {
    SageSaveFile *f = (SageSaveFile *)user;
    char *p;
    FILE *stream;
    long n;
    SageResult r = SAGE_OK;
    if (slot > 1 || !size)
        return SAGE_ERR_ARGUMENT;
    p = path(f, slot ? "sage.b" : "sage.a");
    if (!p)
        return SAGE_ERR_NOMEM;
    stream = fopen(p, "rb");
    sage_free(&f->a, p);
    if (!stream)
        return errno == ENOENT ? SAGE_ERR_NOT_FOUND : SAGE_ERR_RENDER;
    if (fseek(stream, 0, SEEK_END) || (n = ftell(stream)) < 0 || fseek(stream, 0, SEEK_SET)) {
        r = SAGE_ERR_RENDER;
        goto done;
    }
    *size = (size_t)n;
    if (data) {
        if (cap < *size) {
            r = SAGE_ERR_LIMIT;
            goto done;
        }
        if (fread(data, 1, *size, stream) != *size)
            r = SAGE_ERR_RENDER;
    }
done:
    if (fclose(stream) && r == SAGE_OK)
        r = SAGE_ERR_RENDER;
    return r;
}
static SageResult wr(void *user, uint32_t slot, const uint8_t *data, size_t size) {
    SageSaveFile *f = (SageSaveFile *)user;
    char *temp = NULL;
    char *dest = NULL;
    SageResult r = SAGE_ERR_RENDER;
    if (slot > 1 || (!data && size))
        return SAGE_ERR_ARGUMENT;
    temp = path(f, "sage.pending");
    dest = path(f, slot ? "sage.b" : "sage.a");
    if (!temp || !dest) {
        r = SAGE_ERR_NOMEM;
        goto done;
    }
#ifdef _WIN32
    {
        HANDLE h =
            CreateFileA(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        size_t off = 0;
        if (h == INVALID_HANDLE_VALUE)
            goto done;
        while (off < size) {
            DWORD n = 0, chunk = (DWORD)((size - off) > 0x40000000u ? 0x40000000u : size - off);
            if (!WriteFile(h, data + off, chunk, &n, NULL) || !n) {
                CloseHandle(h);
                goto done;
            }
            off += n;
        }
        if (!FlushFileBuffers(h)) {
            CloseHandle(h);
            goto done;
        }
        if (!CloseHandle(h))
            goto done;
        if (!MoveFileExA(temp, dest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            goto done;
        r = SAGE_OK;
    }
#else
    {
        int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600), dir;
        size_t off = 0;
        if (fd < 0)
            goto done;
        while (off < size) {
            ssize_t n = write(fd, data + off, size - off);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                close(fd);
                goto done;
            }
            off += (size_t)n;
        }
        if (fsync(fd)) {
            close(fd);
            goto done;
        }
        if (close(fd) || rename(temp, dest))
            goto done;
        dir = open(f->root, O_RDONLY);
        if (dir < 0)
            goto done;
        if (fsync(dir)) {
            close(dir);
            goto done;
        }
        if (close(dir))
            goto done;
        r = SAGE_OK;
    }
#endif
done:
    if (temp)
        remove(temp);
    sage_free(&f->a, temp);
    sage_free(&f->a, dest);
    return r;
}
SageSaveFile *sage_save_file_open(const char *root, const SageAllocator *a) {
    SageSaveFile *f;
    char *p;
    if (!root || !root[0])
        return NULL;
    f = (SageSaveFile *)sage_calloc(a, 1, sizeof(*f));
    if (!f)
        return NULL;
    f->a = a ? *a : sage_allocator_default();
    f->root = (char *)sage_alloc(&f->a, strlen(root) + 1);
    if (!f->root) {
        sage_free(&f->a, f);
        return NULL;
    }
    strcpy(f->root, root);
    p = path(f, "sage.lock");
    if (!p) {
        sage_free(&f->a, f->root);
        sage_free(&f->a, f);
        return NULL;
    }
#ifdef _WIN32
    f->lock = CreateFileA(p, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, NULL);
    if (f->lock == INVALID_HANDLE_VALUE) {
        sage_free(&f->a, p);
        sage_free(&f->a, f->root);
        sage_free(&f->a, f);
        return NULL;
    }
#else
    f->lock = open(p, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (f->lock < 0 || flock(f->lock, LOCK_EX | LOCK_NB)) {
        if (f->lock >= 0)
            close(f->lock);
        sage_free(&f->a, p);
        sage_free(&f->a, f->root);
        sage_free(&f->a, f);
        return NULL;
    }
#endif
    sage_free(&f->a, p);
    return f;
}
SageSaveStore sage_save_file_store(SageSaveFile *f) {
    SageSaveStore s;
    s.user = f;
    s.read = rd;
    s.write = wr;
    return s;
}
void sage_save_file_close(SageSaveFile *f) {
    SageAllocator a;
    if (!f)
        return;
    a = f->a;
#ifdef _WIN32
    CloseHandle(f->lock);
#else
    close(f->lock);
#endif
    sage_free(&a, f->root);
    sage_free(&a, f);
}
