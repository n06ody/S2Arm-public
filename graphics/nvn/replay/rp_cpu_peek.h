// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#else
#include <sys/uio.h>
#endif

// CPU 不可访问的客体页由内核返回错误，回放线程不直接解引用。
static inline int rp_cpu_peek(const void *src, void *dst, size_t bytes) {
    memset(dst, 0, bytes);
#if defined(__APPLE__)
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)(uintptr_t)src, (vm_size_t)bytes,
                             (vm_address_t)(uintptr_t)dst, &got) == KERN_SUCCESS && got == bytes;
#else
    struct iovec local = {dst, bytes}, remote = {(void *)src, bytes};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)bytes;
#endif
}
