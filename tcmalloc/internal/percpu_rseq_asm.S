// Copyright 2019 The TCMalloc Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Single file to include target specific implementations for percpu.

#include "tcmalloc/internal/percpu.h"

#ifdef __GCC_HAVE_DWARF2_CFI_ASM
#define CFI(...) __VA_ARGS__
#else
#define CFI(...)
#endif

// Include <cet.h> on ELF x86 builds with Intel CET enabled so that this
// translation unit emits the matching NT_GNU_PROPERTY_TYPE_0 note (IBT and/or
// SHSTK) and defines _CET_ENDBR for percpu_rseq_x86_64.S. Keep this outside
// TCMALLOC_PERCPU_RSEQ_SUPPORTED_PLATFORM so non-RSEQ ELF x86 builds still
// preserve CET property notes at link time.
#if defined(__ELF__) && (defined(__x86_64__) || defined(__i386__)) && \
    defined(__CET__)
#include <cet.h>
#endif
#ifndef _CET_ENDBR
#define _CET_ENDBR
#endif

#if TCMALLOC_PERCPU_RSEQ_SUPPORTED_PLATFORM
#if defined(__x86_64__)
#include "tcmalloc/internal/percpu_rseq_x86_64.S"
#elif defined(__aarch64__)
#include "tcmalloc/internal/percpu_rseq_aarch64.S"
#else
#error "RSEQ support expected, but not found."
#endif

// See the comment about data layout in percpu.h for details.
.type tcmalloc_sampler, @object
.type tcmalloc_cached_vcpu, @object
.type tcmalloc_slabs, @object
.type __rseq_abi, @object
.type tcmalloc_rseq_layout, @object
.section .tdata, "awT", @progbits
.globl tcmalloc_sampler
.globl tcmalloc_cached_vcpu
.globl tcmalloc_slabs
.globl __rseq_abi
.globl tcmalloc_rseq_layout
.p2align 6
.zero 64 + 32 - TCMALLOC_SAMPLER_SIZE - 8
tcmalloc_sampler:
.zero TCMALLOC_SAMPLER_SIZE
tcmalloc_cached_vcpu:
.long 0xffffffff  // cpu_id (kCpuIdUninitialized)
tcmalloc_slabs:
.long 0
tcmalloc_rseq_layout:
__rseq_abi:
.long 0           // cpu_id_start
.long 0xffffffff  // cpu_id (kCpuIdUninitialized)
.quad 0           // rseq_cs
.long 0           // flags
.quad 0           // padding
.short 0xffff     // numa_node_id (kCpuIdUninitialized)
.short 0xffff     // vcpu_id (kCpuIdUninitialized)
.size __rseq_abi, 32
.size tcmalloc_sampler, TCMALLOC_SAMPLER_SIZE
.size tcmalloc_slabs, 8

#endif // TCMALLOC_PERCPU_RSEQ_SUPPORTED_PLATFORM

// We do not need an executable stack. Put this outside the
// architecture-specific region above in order to suppress "missing
// .note.GNU-stack section implies executable stack" errors.
//
// Cf. http://en.chys.info/2010/12/note-gnu-stack/
#if defined(__arm__)
.section .note.GNU-stack, "", %progbits
#else
.section .note.GNU-stack, "", @progbits
#endif  // __arm__

