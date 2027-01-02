/* Rax -- A radix tree implementation.
 *
 * Copyright (c) 2017, Redis Ltd.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   * Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *   * Neither the name of Redis nor the names of its contributors may be used
 *     to endorse or promote products derived from this software without
 *     specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/* Allocator selection.
 *
 * This file is used in order to change the Rax allocator at compile time.
 * Just define the following defines to what you want to use. Also add
 * the include of your alternate allocator if needed (not needed in order
 * to use the default libc allocator).
 *
 * Optional usable-size hooks (rax_malloc_usable, rax_realloc_usable,
 * rax_free_with_size) must share the exact same size units as
 * rax_ptr_alloc_size(): on success, '*usable' (if non-NULL) must equal
 * rax_ptr_alloc_size(ptr), rax_free_with_size(ptr, size) is only called
 * with non-NULL pointers and must accept that size for blocks from any
 * allocation path, a failed non-zero realloc must leave the original block
 * valid, and macro definitions must evaluate each argument only once. */

#ifndef RAX_ALLOC_H
#define RAX_ALLOC_H
#include "zmalloc.h"
#define rax_malloc zmalloc
#define rax_realloc zrealloc
#define rax_free zfree
#define rax_ptr_alloc_size zmalloc_size
#ifdef HAVE_MALLOC_SIZE
/* When HAVE_MALLOC_SIZE is defined, zmalloc_usable()/zrealloc_usable() return
 * the same total allocation size as zmalloc_size(), and zfree_with_size()
 * expects that exact size. Without HAVE_MALLOC_SIZE, zmalloc prepends a
 * PREFIX_SIZE header that is included in zmalloc_size() and
 * zmalloc_used_memory(), but excluded from zmalloc_usable() and added
 * internally by zfree_with_size(); in that case rax.c falls back to
 * rax_malloc/rax_realloc/rax_free with rax_ptr_alloc_size. */
#define rax_malloc_usable zmalloc_usable
#define rax_realloc_usable zrealloc_usable
#define rax_free_with_size zfree_with_size
#endif
#endif
