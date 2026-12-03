// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

#if defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

struct guest_zero_span {
    uintptr_t first, end;
    size_t page;
};
enum { GUEST_ZERO_BATCH = 256, GUEST_ZERO_MIN = 256 * 1024, GUEST_ZERO_MAX_PAGES = 4096 };

// mincore is only a rejection filter. Swapped and file-backed pages can be absent too.
static int guest_zero_candidate(const void *src, size_t size, struct guest_zero_span *z) {
    if (size < GUEST_ZERO_MIN || nvn_dirty_tracking_unreliable()) return 0;
    const size_t page = nvn_dirty_page_size();
    const uintptr_t begin = (uintptr_t)src;
    if (!page || (page & (page - 1)) || size > UINTPTR_MAX - begin) return 0;
    const uintptr_t first = begin & ~(uintptr_t)(page - 1);
    const uintptr_t last = (begin + size - 1) & ~(uintptr_t)(page - 1);
    if (last > UINTPTR_MAX - page || (last - first) / page >= GUEST_ZERO_MAX_PAGES) return 0;
    const void *span = nvn_dirty_span(src, size);
    if (!span || !nvn_dirty_page_armed(span, src) || !nvn_dirty_page_armed(span, (const void *)last)) return 0;
    const uintptr_t end = last + page;
    for (uintptr_t at = first; at < end;) {
        unsigned char residency[GUEST_ZERO_BATCH];
        size_t pages = (end - at) / page;
        if (pages > sizeof residency) pages = sizeof residency;
        if (mincore((void *)at, pages * page, residency)) return 0;
        for (size_t i = 0; i < pages; i++) if (residency[i] & 1) return 0;
        at += pages * page;
    }
    *z = (struct guest_zero_span){first, end, page};
    return 1;
}

static int guest_zero_vm_flags(char *flags) {
    // Ordinary anonymous memory only. In particular, userfaultfd and special
    // mappings can supply nonzero data even when no ordinary PTE exists yet.
    int readable = 0;
    const char allowed[] = " rd mr mw me ac sd nh hg nr dd dc rr sr wf ";
    for (char *part = flags + strspn(flags, " \t"); *part && *part != '\n'; part += strspn(part, " \t")) {
        const size_t len = strcspn(part, " \t\n");
        if (len != 2) return 0;
        char token[] = {' ', part[0], part[1], ' ', '\0'};
        if (!strstr(allowed, token)) return 0;
        readable |= part[0] == 'r' && part[1] == 'd';
        part += len;
    }
    return readable;
}

// The smaps header includes the maps permissions, device and name. Require a
// contiguous read-only private anonymous mapping, including boundary pages.
static int guest_zero_private_anon(const struct guest_zero_span *z) {
    FILE *maps = fopen("/proc/self/smaps", "r");
    if (!maps) return 0;
    char line[1024];
    uintptr_t at = z->first, next = 0;
    // Bound the search when our range is preceded by many unrelated mappings.
    for (unsigned i = 0; i < 4096 && at < z->end && fgets(line, sizeof line, maps); i++) {
        if (!strchr(line, '\n')) break;
        if (next && !strncmp(line, "ProtectionKey:", 14)) {
            unsigned key;
            if (sscanf(line + 14, "%u", &key) != 1 || key) break;
        }
        if (next && !strncmp(line, "VmFlags:", 8)) {
            if (!guest_zero_vm_flags(line + 8)) break;
            at = next;
            next = 0;
            continue;
        }
        unsigned long long lo, hi, inode;
        unsigned major, minor;
        char perm[5];
        int consumed;
        if (!strchr(line, '-') || sscanf(line, "%llx-%llx %4s %*s %x:%x %llu%n",
                                         &lo, &hi, perm, &major, &minor, &inode, &consumed) != 6) continue;
        if (next) break;   // Missing VmFlags on the preceding candidate.
        if (hi <= at) continue;
        const char *name = line + consumed + strspn(line + consumed, " \t");
        if (lo > at || hi > UINTPTR_MAX || strcmp(perm, "r--p") || major || minor || inode ||
            (*name != '\n' && strncmp(name, "[anon:", 6) && strcmp(name, "[heap]\n"))) break;
        next = (uintptr_t)hi;
    }
    fclose(maps);
    return at >= z->end;
}

static int guest_zero_no_pte(const struct guest_zero_span *z) {
    const int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int ok = 1;
    for (uintptr_t at = z->first; ok && at < z->end;) {
        uint64_t ptes[GUEST_ZERO_BATCH];
        size_t pages = (z->end - at) / z->page;
        if (pages > GUEST_ZERO_BATCH) pages = GUEST_ZERO_BATCH;
        const uint64_t offset = (uint64_t)(at / z->page) * sizeof ptes[0];
        const size_t bytes = pages * sizeof ptes[0];
        if ((off_t)offset < 0 || (uint64_t)(off_t)offset != offset ||
            pread(fd, ptes, bytes, (off_t)offset) != (ssize_t)bytes) { ok = 0; break; }
        // Reject present, swapped, file/shared, guard, userfaultfd and unknown
        // high flags. Ignore soft-dirty and the PFN/offset fields entirely.
        for (size_t i = 0; i < pages; i++) if (ptes[i] >> 56) { ok = 0; break; }
        at += pages * z->page;
    }
    close(fd);
    return ok;
}

// g_bmu spans the backing and GPU checks and the proof. Do not use a private
// address whose contents can also be reached via a replay alias.
static int guest_zero_proven(const void *src, size_t size, const struct guest_zero_span *z) {
    const uintptr_t lo = (uintptr_t)src, hi = lo + size;
    for (size_t i = 0; i < alias_count; i++) {
        const struct buf_alias *a = &aliases[i];
        if ((a->lo < hi && lo < a->hi) || (a->phys < hi && lo < a->phys + (a->hi - a->lo))) return 0;
    }
    const uint64_t map = nvn_dirty_mapping_generation(), stamp = nvn_dirty_now();
    const void *span = nvn_dirty_span(src, size);
    uint64_t ident, head, end_ident, end_head;
    if (!nvn_dirty_log_open(span, &ident, &head) || !guest_zero_no_pte(z) || !guest_zero_private_anon(z)) return 0;
    for (uintptr_t at = z->first; at < z->end; at += z->page)
        if (!nvn_dirty_page_armed(span, (const void *)at)) return 0;
    return nvn_dirty_span(src, size) == span && nvn_dirty_log_open(span, &end_ident, &end_head) &&
           end_ident == ident && end_head == head && map == nvn_dirty_mapping_generation() &&
           stamp == nvn_dirty_now();
}
#endif
