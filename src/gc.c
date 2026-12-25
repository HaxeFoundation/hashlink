/*
 * Copyright (C)2005-2016 Haxe Foundation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#include "hl.h"
#ifdef HL_WIN
#	undef _GUID
#	include <windows.h>
#else
#	include <sys/types.h>
#	include <sys/mman.h>
#	ifndef HL_CONSOLE
#		include <unistd.h>
#	else
#		include <posix/posix.h>
#	endif
#endif

#if defined(__APPLE__) && defined(__aarch64__)
#	include <pthread.h>
#endif

#if defined(HL_EMSCRIPTEN)
#	include <emscripten/heap.h>
#endif

#if defined(HL_VCC)
#define DRAM_PREFETCH(addr) _mm_prefetch((const char*)(addr), _MM_HINT_T0)
#elif defined(HL_CLANG) || defined (HL_GCC)
#define DRAM_PREFETCH(addr) __builtin_prefetch(addr)
#elif
#define DRAM_PREFETCH(addr)
#endif

#if defined(HL_VCC)
#	define GC_CPU_PAUSE()	_mm_pause()
#elif (defined(HL_CLANG) || defined(HL_GCC)) && (defined(__i386__) || defined(__x86_64__))
#	define GC_CPU_PAUSE()	__builtin_ia32_pause()
#elif (defined(HL_CLANG) || defined(HL_GCC)) && (defined(__aarch64__) || defined(__arm__))
#	define GC_CPU_PAUSE()	__asm__ __volatile__("yield")
#else
#	define GC_CPU_PAUSE()
#endif

#if defined(HL_VCC)
#	include <intrin.h>
#	define GC_NOINLINE		__declspec(noinline)
#	define GC_FORCEINLINE	__forceinline
#	define GC_RETURN_PC	_ReturnAddress()
#	define GC_RETURN_SP	((char*)_AddressOfReturnAddress() + sizeof(void*))
#else
#	define GC_NOINLINE
#	define GC_FORCEINLINE	inline __attribute__((always_inline))
#	define GC_RETURN_PC	NULL
#	define GC_RETURN_SP	NULL
#endif

#define MZERO(ptr,size)		memset(ptr,0,size)

// GC

#define GC_PAGE_BITS	16
#define GC_PAGE_SIZE	(1 << GC_PAGE_BITS)

#ifndef HL_64
#	define gc_hash(ptr)			((unsigned int)(ptr))
#	define GC_LEVEL0_BITS		8
#	define GC_LEVEL1_BITS		8
#else
#	define GC_LEVEL0_BITS		10
#	define GC_LEVEL1_BITS		10

// we currently discard the higher bits
// we should instead have some special handling for them
// in x86-64 user space grows up to 0x8000-00000000 (16 bits base + 31 bits page id)

#ifdef HL_WIN
#	define gc_hash(ptr)			((int_val)(ptr)&0x0000000FFFFFFFFF)
#else
// Linux gives addresses using the following patterns (X=any,Y=small value - can be 0):
//		0x0000000YXXX0000
//		0x0007FY0YXXX0000
static int_val gc_hash( void *ptr ) {
	int_val v = (int_val)ptr;
	return (v ^ ((v >> 33) << 28)) & 0x0000000FFFFFFFFF;
}
#endif

#endif

#define GC_MASK_BITS		16
#define GC_GET_LEVEL1(ptr)	hl_gc_page_map[gc_hash(ptr)>>(GC_MASK_BITS+GC_LEVEL1_BITS)]
#define GC_GET_PAGE(ptr)	GC_GET_LEVEL1(ptr)[(gc_hash(ptr)>>GC_MASK_BITS)&GC_LEVEL1_MASK]
#define GC_LEVEL1_MASK		((1 << GC_LEVEL1_BITS) - 1)

#define PAGE_KIND_BITS		2
#define PAGE_KIND_MASK		((1 << PAGE_KIND_BITS) - 1)

#if defined(HL_DEBUG) && !defined(HL_CONSOLE)
#	define GC_DEBUG
#	define GC_MEMCHK
#endif

#define GC_INTERIOR_POINTERS
#define GC_PRECISE

#ifndef HL_THREADS
#	define GC_MAX_MARK_THREADS 1
#else
#	ifndef GC_MAX_MARK_THREADS
#	define GC_MAX_MARK_THREADS 16
#	endif
#endif

#define out_of_memory(reason)		hl_fatal("Out of Memory (" reason ")")

typedef struct _gc_pheader gc_pheader;

// page + private total reserved data per page
typedef void (*gc_page_iterator)( gc_pheader *, int );
// block-ptr + size
typedef void (*gc_block_iterator)( void *, int );

//#define GC_EXTERN_API

#ifdef GC_EXTERN_API
typedef void* gc_allocator_page_data;

// Initialize the allocator
void gc_allocator_init();

// Get the block size within the given page. The block validity has already been checked.
int gc_allocator_fast_block_size( gc_pheader *page, void *block );

// Get the block id within the given page, or -1 if it's an invalid ptr. The block is already checked within page bounds
int gc_allocator_get_block_id( gc_pheader *page, void *block );

// Same as get_block_id but handles interior pointers and modify the block value
int gc_allocator_get_block_id_interior( gc_pheader *page, void **block );

// Clear "mark_bmp" for all pages. Can run at the same time as allocations.
void gc_clear_marks();

// Called when marking ends, while the world is stopped: swap "bmp" and "mark_bmp" for all pages
void gc_swap_marks();

// Called after gc_swap_marks: should call finalizers
void gc_allocator_after_mark();

// Called after gc_allocator_after_mark: free empty pages, checking at most "max" pages.
// Returns true if it needs to be called again
bool gc_flush_empty_pages( int max );

// Allocate a block with given size using the specified page kind.
// Returns NULL if no block could be allocated
// Sets size to really allocated size (could be larger)
// Sets size to -1 if allocation refused (required size is invalid)
void *gc_allocator_alloc( int *size, int page_kind );

// returns the number of pages allocated and private data size (global)
void gc_get_stats( int *page_count, int *private_data);
void gc_iter_pages( gc_page_iterator i );
void gc_iter_live_blocks( gc_pheader *p, gc_block_iterator i );

#else
#	include "allocator.h"
#endif

struct _gc_pheader {
	// const
	unsigned char *base;
	unsigned char *bmp; // allocated blocks
	unsigned char *mark_bmp; // blocks reached by the current marking
	int page_size;
	int page_kind;
	gc_allocator_page_data alloc;
	gc_pheader *next_page;
	void *owner;
	int owner_gen;
#ifdef GC_DEBUG
	int page_id;
#endif
};

#ifdef HL_64
#	define INPAGE(ptr,page) ((unsigned char*)(ptr) >= (page)->base && (unsigned char*)(ptr) < (page)->base + (page)->page_size)
#else
#	define INPAGE(ptr,page) true
#endif

#define GC_PROFILE		1
#define GC_DUMP_MEM		2
#define GC_NO_THREADS	4
#define GC_FORCE_MAJOR	8
#define GC_PROFILE_MEM  16
#define GC_NO_CONCURRENT 32

#define GC_BMP_SIZE(blocks)	((((blocks) + 63) >> 6) << 3)

static int gc_flags = 0;
static int gc_verify = 0;
static gc_pheader *gc_level1_null[1<<GC_LEVEL1_BITS] = {NULL};
static gc_pheader **hl_gc_page_map[1<<GC_LEVEL0_BITS] = {NULL};
static gc_pheader *gc_free_pheaders = NULL;

static gc_pheader *gc_alloc_page( int size, int kind, int block_count );
static void gc_free_page( gc_pheader *page, int block_count );

static volatile int gc_slice_gen = 1;

#ifndef HL_THREADS
#	define GC_MEMORY_BARRIER()
#	define GC_RELEASE_BARRIER()
#	define GC_ACQUIRE_BARRIER()
#elif defined(HL_VCC)
#	define GC_MEMORY_BARRIER()	MemoryBarrier()
#	if defined(_M_ARM) || defined(_M_ARM64)
#		define GC_RELEASE_BARRIER()	MemoryBarrier()
#		define GC_ACQUIRE_BARRIER()	MemoryBarrier()
#	else
#		define GC_RELEASE_BARRIER()	_ReadWriteBarrier()
#		define GC_ACQUIRE_BARRIER()	_ReadWriteBarrier()
#	endif
#else
#	define GC_MEMORY_BARRIER()	__sync_synchronize()
#	define GC_RELEASE_BARRIER()	__atomic_thread_fence(__ATOMIC_RELEASE)
#	define GC_ACQUIRE_BARRIER()	__atomic_thread_fence(__ATOMIC_ACQUIRE)
#endif

// set while the world is stopped only, tested by the write barrier
HL_PRIM int hl_gc_marking = 0;
static unsigned int **gc_marking_limits = NULL;
static int gc_marking_limits_count = 0;

static void gc_set_marking( bool b ) {
	int i;
	hl_gc_marking = b;
	for(i=0;i<gc_marking_limits_count;i++)
		*gc_marking_limits[i] = b ? 0 : 0xFFFFFFFF;
}

// returns true if one of the bits was not set
static bool atomic_bit_set( unsigned char *addr, unsigned char bitmask ) {
	if( GC_MAX_MARK_THREADS <= 1 ) {
		unsigned char v = *addr;
		bool b = (v & bitmask) != bitmask;
		if( b ) *addr = v | bitmask;
		return b;
	}
#	if defined(HL_VCC)
	return ((unsigned)InterlockedOr8((char*)addr,(char)bitmask) & bitmask) != bitmask;
#	elif defined(HL_CLANG) || defined(HL_GCC)
	return (__sync_fetch_and_or(addr,bitmask) & bitmask) != bitmask;
#	else
	hl_fatal("Not implemented");
	return false;
#	endif
}

#ifndef GC_EXTERN_API
#include "allocator.c"
#endif

static hl_threads_info gc_threads;

HL_THREAD_STATIC_VAR hl_thread_info *current_thread;

#if !defined(GC_EXTERN_API) && defined(HL_THREADS) && !defined(GC_DEBUG) && !defined(GC_MEMCHK)
#	define GC_SLICES
#	define GC_SLICE_BYTES		2048
#	define GC_SLICE_SLOTS		(GC_FIXED_PARTS << PAGE_KIND_BITS)

typedef struct {
	unsigned char *cur;
	unsigned char *end;
	int block_size;
	int gen;
} gc_slice;

HL_THREAD_STATIC_VAR gc_slice gc_slices[GC_SLICE_SLOTS];

static int gc_slice_part( int size, int kind ) {
	int sz = size + ((-size) & (GC_ALIGN - 1));
	if( sz > GC_SIZES[GC_FIXED_PARTS-1] || kind == MEM_KIND_FINALIZER )
		return -1;
	return (sz >> GC_ALIGN_BITS) - 1;
}

#	define GC_VAR_PARTS		2

typedef struct {
	gc_pheader *page;
	int gen;
} gc_var_page;

HL_THREAD_STATIC_VAR gc_var_page gc_var_pages[GC_VAR_PARTS << PAGE_KIND_BITS];
HL_THREAD_STATIC_VAR int64 gc_var_bytes;
HL_THREAD_STATIC_VAR int64 gc_var_count;

static int gc_var_part( int *size, int kind ) {
	int sz = *size + ((-*size) & (GC_ALIGN - 1));
	if( sz <= GC_SIZES[GC_FIXED_PARTS-1] || kind == MEM_KIND_FINALIZER )
		return -1;
	int p;
	for(p=GC_FIXED_PARTS;p<GC_FIXED_PARTS+GC_VAR_PARTS;p++) {
		int block = GC_SIZES[p];
		int query = sz + ((-sz) & (block - 1));
		if( query < block * 255 ) {
			*size = query;
			return p;
		}
	}
	return -1;
}
#endif

static struct {
	int64 total_requested;
	int64 total_allocated;
	int64 last_mark;
	int64 last_mark_allocs;
	int64 pages_total_memory;
	int64 allocation_count;
	int64 free_memory;
	int pages_count;
	int pages_allocated;
	int pages_blocks;
	int mark_bytes;
	double mark_time;
	int mark_count;
	int alloc_time; // only measured if gc_profile active
} gc_stats = {0};

static struct {
	int64 total_allocated;
	int64 allocation_count;
	int alloc_time;
} last_profile;

#ifdef HL_WIN
#	define TIMESTAMP() ((int)GetTickCount())
#else
#	define TIMESTAMP() 0
#endif

// -------------------------  ROOTS ----------------------------------------------------------

static void ***gc_roots = NULL;
static int gc_roots_count = 0;
static int gc_roots_max = 0;

HL_API hl_thread_info *hl_get_thread() {
	return current_thread;
}

// never inlined : its return address is the frame that saved the context
static GC_NOINLINE void gc_save_context(hl_thread_info *t, void *prev_stack, void *caller_pc, void *caller_sp ) {
	t->gc_ctx_seq++;
	GC_RELEASE_BARRIER();
	hl_setjmp(t->gc_regs);
	t->gc_ctx_pc = GC_RETURN_PC;
	t->gc_ctx_sp = GC_RETURN_SP;
	t->gc_ctx_caller_pc = caller_pc;
	t->gc_ctx_caller_sp = caller_sp;
	// some compilers (such as clang) might push/pop some callee registers in call
	// to gc_save_context (or before) which might hold a gc value !
	// let's capture them immediately in extra per-thread data
	t->stack_cur = &prev_stack;

#	ifndef HL_DEBUG
	void* stack_cur = &t;
	// We have no guarantee prev_stack is pointer-aligned
	// All calls are passing a pointer to a bool, which is aligned on 1 byte
	// If pointer is wrongly aligned, the extra_stack_data is misaligned
	// and register pointers save in stack will not be discovered correctly by the GC
	uintptr_t aligned_prev_stack = ((uintptr_t)prev_stack) & ~(sizeof(void*) - 1);
	prev_stack = (void*)aligned_prev_stack;
	int size = (int)((char*)prev_stack - (char*)stack_cur) / sizeof(void*);
	if( size > HL_MAX_EXTRA_STACK ) hl_fatal("GC_SAVE_CONTEXT");
	t->extra_stack_size = size;
	memcpy(t->extra_stack_data, prev_stack, size*sizeof(void*));
#	endif
	GC_RELEASE_BARRIER();
	t->gc_ctx_seq++;
}

#ifndef HL_THREADS
#	define gc_global_lock(_)
#else
static void gc_global_lock( bool lock ) {
	hl_thread_info *t = current_thread;
	bool mt = (gc_flags & GC_NO_THREADS) == 0;
	if( !t && gc_threads.count == 0 ) return;
	if( lock ) {
		if( !t )
			hl_fatal("Can't lock GC in unregistered thread");
		if( mt ) gc_save_context(t,&lock,NULL,NULL);
		GC_MEMORY_BARRIER();
		t->gc_blocking++;
		if( mt ) hl_mutex_acquire(gc_threads.global_lock);
	} else {
		t->gc_blocking--;
		if( mt ) hl_mutex_release(gc_threads.global_lock);
	}
}
#endif

HL_PRIM void hl_global_lock( bool lock ) {
	if( lock )
		hl_mutex_acquire(gc_threads.exclusive_lock);
	else
		hl_mutex_release(gc_threads.exclusive_lock);
}

HL_PRIM void hl_add_root( void *r ) {
	gc_global_lock(true);
	if( gc_roots_count == gc_roots_max ) {
		int nroots = gc_roots_max ? (gc_roots_max << 1) : 16;
		void ***roots = (void***)malloc(sizeof(void*)*nroots);
		memcpy(roots,gc_roots,sizeof(void*)*gc_roots_count);
		free(gc_roots);
		gc_roots = roots;
		gc_roots_max = nroots;
	}
	gc_roots[gc_roots_count++] = (void**)r;
	gc_global_lock(false);
}

HL_PRIM void hl_remove_root( void *v ) {
	int i;
	gc_global_lock(true);
	for(i=gc_roots_count-1;i>=0;i--)
		if( gc_roots[i] == (void**)v ) {
			gc_roots_count--;
			gc_roots[i] = gc_roots[gc_roots_count];
			break;
		}
	gc_global_lock(false);
}

HL_PRIM gc_pheader *hl_gc_get_page( void *v ) {
	gc_pheader *page = GC_GET_PAGE(v);
	if( page && !INPAGE(v,page) )
		page = NULL;
	return page;
}

// -------------------------  THREADS ----------------------------------------------------------

HL_API int hl_thread_id();

HL_API void hl_register_thread( void *stack_top ) {
	if( hl_get_thread() )
		hl_fatal("Thread already registered");

	hl_thread_info *t = (hl_thread_info*)malloc(sizeof(hl_thread_info));
	memset(t, 0, sizeof(hl_thread_info));
	t->thread_id = hl_thread_id();
	#ifdef HL_MAC
	t->mach_thread_id = mach_thread_self();
	t->pthread_id = (pthread_t)hl_thread_current();
	#endif
	t->stack_top = stack_top;
	t->flags = HL_TRACK_MASK << HL_TREAD_TRACK_SHIFT;
	current_thread = t;
	hl_add_root(&t->exc_value);
	hl_add_root(&t->exc_handler);

	gc_global_lock(true);
	hl_thread_info **all = (hl_thread_info**)malloc(sizeof(void*) * (gc_threads.count + 1));
	memcpy(all,gc_threads.threads,sizeof(void*)*gc_threads.count);
	gc_threads.threads = all;
	all[gc_threads.count++] = t;
	gc_global_lock(false);
}

HL_API void hl_unregister_thread() {
	int i;
	hl_thread_info *t = hl_get_thread();
	if( !t )
		hl_fatal("Thread not registered");
	hl_remove_root(&t->exc_value);
	hl_remove_root(&t->exc_handler);
#	ifdef GC_SLICES
	memset(gc_slices,0,sizeof(gc_slices));
#	endif
	gc_global_lock(true);
	for(i=0;i<gc_threads.count;i++)
		if( gc_threads.threads[i] == t ) {
			memmove(gc_threads.threads + i, gc_threads.threads + i + 1, sizeof(void*) * (gc_threads.count - i - 1));
			gc_threads.count--;
			break;
		}
	free(t);
	current_thread = NULL;
	// don't use gc_global_lock(false)
	hl_mutex_release(gc_threads.global_lock);
}

HL_API hl_threads_info *hl_gc_threads_info() {
	return &gc_threads;
}

static int gc_stop_depth = 0;

static void gc_stop_world( bool b ) {
#	ifdef HL_THREADS
	if( b ) {
		int i;
		gc_stop_depth++;
		gc_threads.stopping_world = true;
		GC_MEMORY_BARRIER();
		for(i=0;i<gc_threads.count;i++) {
			hl_thread_info *t = gc_threads.threads[i];
			while( t->gc_blocking == 0 ) {}; // spinwait
		}
		GC_MEMORY_BARRIER();
	} else {
		// releasing global lock will release all threads
		if( --gc_stop_depth == 0 ) {
			GC_RELEASE_BARRIER();
			gc_threads.stopping_world = false;
		}
	}
#	else
	if( b ) gc_save_context(current_thread,&b,NULL,NULL);
#	endif
}

// -------------------------  ALLOCATOR ----------------------------------------------------------

#ifdef GC_DEBUG
static int PAGE_ID = 0;
#endif

HL_API void hl_gc_dump_memory( const char *filename );
static void gc_major( void );

static void *gc_will_collide( void *p, int size ) {
#	ifdef HL_64
	int i;
	for(i=0;i<size>>GC_MASK_BITS;i++) {
		void *ptr = (unsigned char*)p + (i<<GC_MASK_BITS);
		if( GC_GET_PAGE(ptr) )
			return ptr;
	}
#	endif
	return NULL;
}

static void gc_free_page_memory( void *ptr, int page_size );
static void *gc_alloc_page_memory( int size );

static gc_pheader *gc_alloc_page( int size, int kind, int block_count ) {
	unsigned char *base = (unsigned char*)gc_alloc_page_memory(size);
	if( !base ) {
		int pages = gc_stats.pages_allocated;
		gc_major();
		if( pages != gc_stats.pages_allocated )
			return gc_alloc_page(size, kind, block_count);
		// big block : report stack trace - we should manage to handle it
		if( size >= (8 << 20) ) {
			gc_global_lock(false);
			hl_error("Failed to alloc %d KB",size>>10);
		}
		if( gc_flags & GC_DUMP_MEM ) hl_gc_dump_memory("hlmemory.dump");
		out_of_memory("pages");
	}

	gc_pheader *p = gc_free_pheaders;
	if( !p ) {
		// alloc pages by chunks so we get good memory locality
		int i, count = 100;
		gc_pheader *head = (gc_pheader*)malloc(sizeof(gc_pheader)*count);
		p = head;
		for(i=1;i<count-1;i++) {
			p->next_page = head + i;
			p = p->next_page;
		}
		p->next_page = NULL;
		p = gc_free_pheaders = head;
	}
	gc_free_pheaders = p->next_page;
	memset(p,0,sizeof(gc_pheader));
	p->base = (unsigned char*)base;
	p->page_size = size;

#	ifdef HL_64
	void *ptr = gc_will_collide(p->base,size);
	if( ptr ) {
#		ifdef HL_VCC
		printf("GC Page HASH collide %IX %IX\n",(int_val)GC_GET_PAGE(ptr),(int_val)ptr);
#		else
		printf("GC Page HASH collide %lX %lX\n",(int_val)GC_GET_PAGE(ptr),(int_val)ptr);
#		endif
		return gc_alloc_page(size, kind, block_count);
	}
#endif

#	if defined(GC_DEBUG)
	memset(base,0xDD,size);
	p->page_id = PAGE_ID++;
#	else
	// prevent false positive to access invalid type
	if( kind == MEM_KIND_DYNAMIC ) memset(base, 0, size);
#	endif
	if( ((int_val)base) & ((1<<GC_MASK_BITS) - 1) )
		hl_fatal("Page memory is not correctly aligned");
	p->page_size = size;
	p->page_kind = kind;
	p->bmp = (unsigned char*)calloc(2,GC_BMP_SIZE(block_count));
	if( !p->bmp ) out_of_memory("markbits");
	p->mark_bmp = p->bmp + GC_BMP_SIZE(block_count);

	// update stats
	gc_stats.pages_count++;
	gc_stats.pages_allocated++;
	gc_stats.pages_blocks += block_count;
	gc_stats.pages_total_memory += size;
	gc_stats.mark_bytes += GC_BMP_SIZE(block_count) * 2;

	// register page in page map, which can be read by concurrent marking
	int i;
	GC_RELEASE_BARRIER();
	for(i=0;i<size>>GC_MASK_BITS;i++) {
		void *ptr = p->base + (i<<GC_MASK_BITS);
		if( GC_GET_LEVEL1(ptr) == gc_level1_null ) {
			gc_pheader **level = (gc_pheader**)malloc(sizeof(void*) * (1<<GC_LEVEL1_BITS));
			MZERO(level,sizeof(void*) * (1<<GC_LEVEL1_BITS));
			GC_RELEASE_BARRIER();
			GC_GET_LEVEL1(ptr) = level;
		}
		GC_GET_PAGE(ptr) = p;
	}

	return p;
}

static void gc_free_page( gc_pheader *ph, int block_count ) {
	int i;
	for(i=0;i<ph->page_size>>GC_MASK_BITS;i++) {
		void *ptr = ph->base + (i<<GC_MASK_BITS);
		GC_GET_PAGE(ptr) = NULL;
	}
	gc_stats.pages_count--;
	gc_stats.pages_blocks -= block_count;
	gc_stats.pages_total_memory -= ph->page_size;
	gc_stats.mark_bytes -= GC_BMP_SIZE(block_count) * 2;
	free(ph->bmp < ph->mark_bmp ? ph->bmp : ph->mark_bmp);
	gc_free_page_memory(ph->base,ph->page_size);
	ph->next_page = gc_free_pheaders;
	gc_free_pheaders = ph;
}

static void gc_check_mark();

void *hl_gc_alloc_gen( hl_type *t, int size, int flags ) {
	void *ptr;
	int time = 0;
	int allocated = 0;
	if( size == 0 )
		return NULL;
	if( size < 0 )
		hl_error("Invalid allocation size");
#	ifdef GC_SLICES
	if( !hl_is_tracking(HL_TRACK_ALLOC) ) {
		int kind = flags & PAGE_KIND_MASK;
		int part = gc_slice_part(size, kind);
		if( part >= 0 ) {
			gc_slice *s = &gc_slices[(part << PAGE_KIND_BITS) | kind];
			if( s->gen == gc_slice_gen && s->cur < s->end ) {
				ptr = s->cur;
				allocated = s->block_size;
				s->cur += allocated;
				if( flags & MEM_ZERO )
					MZERO(ptr,allocated);
				else if( MEM_HAS_PTR(flags) && allocated != size )
					MZERO((char*)ptr+size,allocated-size);
				return ptr;
			}
		}
	}
#	endif
#	ifdef GC_SLICES
	if( !hl_is_tracking(HL_TRACK_ALLOC) ) {
		int kind = flags & PAGE_KIND_MASK;
		int vsize = size;
		int part = gc_var_part(&vsize, kind);
		if( part >= 0 ) {
			gc_var_page *vp = &gc_var_pages[((part - GC_FIXED_PARTS) << PAGE_KIND_BITS) | kind];
			if( vp->gen == gc_slice_gen && vp->page && (ptr = gc_alloc_var_owned(vp->page, part, vsize)) != NULL ) {
				gc_var_bytes += vsize;
				gc_var_count++;
				if( flags & MEM_ZERO )
					MZERO(ptr,vsize);
				else if( MEM_HAS_PTR(flags) && vsize != size )
					MZERO((char*)ptr+size,vsize-size);
				return ptr;
			}
		}
	}
#	endif
	gc_global_lock(true);
#	ifdef GC_SLICES
	gc_stats.allocation_count += gc_var_count;
	gc_stats.total_requested += gc_var_bytes;
	gc_stats.total_allocated += gc_var_bytes;
	gc_var_count = 0;
	gc_var_bytes = 0;
#	endif
	gc_check_mark();
#	ifdef GC_MEMCHK
	size += HL_WSIZE;
#	endif
	if( gc_flags & GC_PROFILE ) time = TIMESTAMP();
	{
		allocated = size;
		gc_stats.allocation_count++;
		gc_stats.total_requested += size;
#		ifdef GC_PRINT_ALLOCS_SIZES
#		define MAX_WORDS 16
		static int SIZE_CATEGORIES[MAX_WORDS] = {0};
		static int LARGE_BLOCKS[33] = {0};
		int wsize = (size + sizeof(void*) - 1) & ~(sizeof(void*)-1);
		if( wsize < MAX_WORDS * sizeof(void*) )
			SIZE_CATEGORIES[wsize/sizeof(void*)]++;
		else {
			int k = 0;
			while( size > (1<<k) && k < 20 ) {
				k++;
			}
			LARGE_BLOCKS[k]++;
		}
		if( (gc_stats.allocation_count & 0xFFFF) == 0 ) {
			int i;
			for(i=0;i<MAX_WORDS;i++)
				if( SIZE_CATEGORIES[i] )
					printf("%d=%.1f ",i*sizeof(void*),(SIZE_CATEGORIES[i] * 100.) / gc_stats.allocation_count);
			for(i=0;i<33;i++)
				if( LARGE_BLOCKS[i] )
					printf("%d=%.2f ",1<<i,(LARGE_BLOCKS[i] * 100.) / gc_stats.allocation_count);
			printf("%d\n",gc_stats.allocation_count);
		}
#		endif
#		ifdef GC_SLICES
		int tpart = hl_is_tracking(HL_TRACK_ALLOC) ? -1 : gc_slice_part(size, flags & PAGE_KIND_MASK);
		if( tpart >= 0 ) {
			int kind = flags & PAGE_KIND_MASK;
			int bsize = GC_SIZES[tpart];
			int max = GC_SLICE_BYTES / bsize;
			int n = 0;
			unsigned char *slice;
			if( max < 4 ) max = 4;
			slice = (unsigned char*)gc_alloc_fixed(tpart, kind, max, &n);
			gc_slice *s = &gc_slices[(tpart << PAGE_KIND_BITS) | kind];
			s->block_size = bsize;
			s->cur = slice + bsize;
			s->end = slice + n * bsize;
			s->gen = gc_slice_gen;
			allocated = bsize;
			ptr = slice;
			// account the whole slice, so that gc_check_mark keeps triggering at the
			// same heap growth rate
			gc_stats.allocation_count += n - 1;
			gc_stats.total_requested += (int64)(n - 1) * bsize;
			gc_stats.total_allocated += (int64)n * bsize;
		} else
#		endif
#		ifdef GC_SLICES
		if( !hl_is_tracking(HL_TRACK_ALLOC) && current_thread && gc_var_part(&allocated, flags & PAGE_KIND_MASK) >= 0 ) {
			int kind = flags & PAGE_KIND_MASK;
			int part = gc_var_part(&allocated, kind); // same partition, allocated is already rounded
			gc_var_page *vp = &gc_var_pages[((part - GC_FIXED_PARTS) << PAGE_KIND_BITS) | kind];
			gc_pheader *page = NULL;
			// the previous page is full : given back
			if( vp->gen == gc_slice_gen && vp->page )
				vp->page->owner = NULL;
			ptr = gc_alloc_var(part, allocated, kind, current_thread, &page);
			vp->page = page;
			vp->gen = gc_slice_gen;
			gc_stats.total_allocated += allocated;
		} else
#		endif
		{
			ptr = gc_allocator_alloc(&allocated,flags & PAGE_KIND_MASK);
			if( ptr == NULL ) {
				if( allocated < 0 ) {
					gc_global_lock(false);
					hl_error("Required memory allocation too big");
				}
				hl_fatal("TODO");
			}
			gc_stats.total_allocated += allocated;
		}
	}
	if( gc_flags & GC_PROFILE ) gc_stats.alloc_time += TIMESTAMP() - time;
#	ifdef GC_DEBUG
	memset(ptr,0xCD,allocated);
#	endif
	if( flags & MEM_ZERO )
		MZERO(ptr,allocated);
	else if( MEM_HAS_PTR(flags) && allocated != size )
		MZERO((char*)ptr+size,allocated-size); // erase possible pointers after data
#	ifdef GC_MEMCHK
	memset((char*)ptr+(allocated - HL_WSIZE),0xEE,HL_WSIZE);
#	endif
	gc_global_lock(false);
	hl_track_call(HL_TRACK_ALLOC, on_alloc(t,size,flags,ptr));
	return ptr;
}

// -------------------------  MARKING ----------------------------------------------------------

typedef struct {
	void **cur;
	void **end;
	int size;
} gc_mstack;

typedef struct {
	gc_mstack stack;
	hl_semaphore *ready;
	int mark_count;
	volatile int has_work;
	bool clear_marks;
	hl_thread *tid;
} gc_mthread;

static float gc_mark_threshold = 0.2f;
static gc_mstack global_mark_stack = {0};
static int gc_mark_threads = GC_MAX_MARK_THREADS;
static volatile int gc_mark_workers = 1; // number of threads used by the current marking
static gc_mthread mark_threads[GC_MAX_MARK_THREADS] = {0};
static volatile unsigned int mark_threads_active = 0;
static hl_semaphore *mark_threads_done;
static volatile bool gc_marking = false;
static volatile bool gc_mark_cancel = false;
static int gc_mark_spin = 2000;

#define GC_STACK_BEGIN(st) register void **__current_stack = (st)->cur; gc_mstack *__current_mstack = st;
#define GC_STACK_END() __current_mstack->cur = __current_stack;
#define GC_STACK_RESUME() __current_stack = __current_mstack->cur;
#define GC_STACK_COUNT(st) ((st)->size - ((st)->end - (st)->cur) - 1)

#define GC_PUSH_GEN(ptr,page) \
	if( MEM_HAS_PTR((page)->page_kind) ) { \
		if( __current_stack == __current_mstack->end ) { __current_mstack->cur = __current_stack; __current_stack = hl_gc_mark_grow(__current_mstack); } \
		*__current_stack++ = ptr; \
	}

#ifdef HL_THREADS
#	define GC_THREADS 1
#else
#	define GC_THREADS 0
#endif

HL_PRIM void **hl_gc_mark_grow( gc_mstack *stack ) {
	int nsize = stack->size ? (((stack->size * 3) >> 1) & ~1) : 256;
	void **nstack = (void**)malloc(sizeof(void**) * nsize);
	void **base_stack = stack->end - stack->size;
	int avail = (int)(stack->cur - base_stack);
	if( nstack == NULL ) {
		out_of_memory("markstack");
		return NULL;
	}
	memcpy(nstack, base_stack, avail * sizeof(void*));
	free(base_stack);
	stack->size = nsize;
	stack->end = nstack + nsize;
	stack->cur = nstack + avail;
	if( avail == 0 )
		*stack->cur++ = 0;
	return stack->cur;
}

static bool atomic_mask_unset( volatile unsigned int *addr, unsigned int bitmask ) {
#	if defined(HL_VCC)
	return (((unsigned)_InterlockedAnd((volatile long*)addr,(long)~bitmask)) & bitmask) != 0;
#	elif defined(HL_CLANG) || defined(HL_GCC)
	return (__sync_fetch_and_and(addr,~bitmask) & bitmask) != 0;
#	else
	hl_fatal("Not implemented");
	return false;
#	endif
}

static bool atomic_mask_set( volatile unsigned int *addr, unsigned int bitmask ) {
#	if defined(HL_VCC)
	return (((unsigned)_InterlockedOr((volatile long*)addr,(long)bitmask)) & bitmask) == 0;
#	elif defined(HL_CLANG) || defined(HL_GCC)
	return (__sync_fetch_and_or(addr,bitmask) & bitmask) == 0;
#	else
	hl_fatal("Not implemented");
	return false;
#	endif
}

static void gc_dispatch_mark( gc_mstack *st, bool all ) {
	int nthreads = 0;
	int i;
	int workers = gc_mark_workers;
	if( mark_threads_active == (1<<workers) - 1 )
		return;
	for(i=0;i<workers;i++)
		if( (mark_threads_active&(1<<i)) == 0 )
			nthreads++;
	if( nthreads == 0 )
		return;
	int count = all ? (GC_STACK_COUNT(st) + nthreads - 1) / nthreads : GC_STACK_COUNT(st) / (nthreads + 1);
	if( count == 0 )
		return;
	for(i=0;i<workers;i++) {
		gc_mthread *t = &mark_threads[i];
		if( !atomic_mask_set(&mark_threads_active,1<<i) )
			continue;
		int push = GC_STACK_COUNT(st);
		if( push > count ) push = count;
		while( t->stack.size <= push )
			hl_gc_mark_grow(&t->stack);
		if( GC_STACK_COUNT(&t->stack) != 0 )
			hl_fatal("assert");
		st->cur -= push;
		memcpy(t->stack.cur, st->cur, push * sizeof(void*));
		t->stack.cur += push;
		if( !all ) {
			hl_semaphore_release(t->ready);
			t->has_work = 1;
		}
	}
	if( all ) {
		if( nthreads != workers ) hl_fatal("assert");
		for(i=0;i<workers;i++) {
			gc_mthread *t = &mark_threads[i];
			hl_semaphore_release(t->ready);
			t->has_work = 1;
		}
	}
}

#define REGULAR_BITS 8
#define GC_MARK_BATCH	64

static struct {
	int size;
	int count;
	void **olds;
	void **news;
} gc_remap = {0};

static void *gc_remap_find( void *p );

// Returns true if the block was not already marked. Not allocated blocks are ignored : they can only
// be reached by a dead pointer and might get allocated (and marked) at any time.
static GC_FORCEINLINE bool gc_mark_block( gc_pheader *page, int bid ) {
	int pos = bid >> 3;
	unsigned char mask = (unsigned char)(1<<(bid&7));
	if( (((volatile unsigned char*)page->mark_bmp)[pos] & mask) != 0 )
		return false;
	if( (((volatile unsigned char*)page->bmp)[pos] & mask) == 0 )
		return false;
	GC_ACQUIRE_BARRIER();
	return atomic_bit_set(page->mark_bmp + pos,mask);
}

static GC_FORCEINLINE int gc_flush_mark_gen( gc_mstack *stack, bool remap ) {
	GC_STACK_BEGIN(stack);
	if( !__current_stack ) return 0;
	int count = 0;
	int regular_mask = 1 << REGULAR_BITS;
	void *batch[GC_MARK_BATCH];
	int bcount = 0, bpos = 0;
	while( true ) {
		if( bpos == bcount ) {
			bcount = 0;
			if( gc_mark_cancel )
				__current_stack = __current_mstack->end - __current_mstack->size + 1;
			while( bcount < GC_MARK_BATCH ) {
				void *b = *--__current_stack;
				if( !b ) { __current_stack++; break; }
				DRAM_PREFETCH(b);
				batch[bcount++] = b;
			}
			if( bcount == 0 ) break;
			bpos = 0;
		}
		void **block = (void**)batch[bpos++];
		gc_pheader *page = GC_GET_PAGE(block);
		unsigned int *mark_bits = NULL;
		int pos = 0, nwords;
#		ifdef GC_DEBUG
		vdynamic *ptr = (vdynamic*)block;
		ptr += 0; // prevent unreferenced warning
#		endif
		if( (count++ & (1 << REGULAR_BITS)) != regular_mask && GC_MAX_MARK_THREADS > 1 && gc_mark_workers > 1 ) {
			regular_mask = regular_mask ? 0 : 1 << REGULAR_BITS;
			GC_STACK_END();
			gc_dispatch_mark(stack,false);
			GC_STACK_RESUME();
		}
		int size = gc_allocator_fast_block_size(page, block);
#		ifdef GC_DEBUG
		if( size <= 0 ) hl_fatal("assert");
#		endif
		nwords = size / HL_WSIZE;
#		ifdef GC_PRECISE
		if( page->page_kind == MEM_KIND_DYNAMIC ) {
			hl_type *t = *(hl_type**)block;
#			ifdef GC_DEBUG
#				ifdef HL_64
				if( (int_val)t == 0xDDDDDDDDDDDDDDDD ) continue;
#				else
				if( (int_val)t == 0xDDDDDDDD ) continue;
#				endif
#			endif
			if( !t )
				continue; // skip not allocated block
			if( t->mark_bits && t->kind != HFUN ) {
				mark_bits = t->mark_bits;
				if( t->kind == HENUM ) {
					mark_bits += ((venum*)block)->index;
					block += 2;
					nwords -= 2;
				} else {
					block++;
					pos++;
				}
			}
		}
#		endif
		while( pos < nwords ) {
			void *p;
			if( mark_bits && (mark_bits[pos >> 5] & (1 << (pos&31))) == 0 ) {
				pos++;
				block++;
				continue;
			}
			p = *(void*volatile*)block++; // can be modified while we are marking
			pos++;
			if( !p ) continue;
			if( remap ) {
				void *np = gc_remap_find(p);
				if( np ) {
					block[-1] = np;
					p = np;
				}
			}
			page = GC_GET_PAGE(p);
			if( !page || !INPAGE(p,page) ) continue;
			int bid = gc_allocator_get_block_id(page,p);
			if( bid < 0 ) continue;
			if( !gc_mark_block(page,bid) ) continue;
			if( MEM_HAS_PTR(page->page_kind) ) DRAM_PREFETCH(p);
			GC_PUSH_GEN(p,page);
		}
	}
	GC_STACK_END();
	return count;
}

static GC_NOINLINE int gc_flush_mark_remap( gc_mstack *stack ) {
	return gc_flush_mark_gen(stack, true);
}

static int gc_flush_mark( gc_mstack *stack ) {
	if( gc_remap.count ) return gc_flush_mark_remap(stack);
	return gc_flush_mark_gen(stack, false);
}

ASAN_DISABLE
static void gc_mark_stack( void *start, void *end ) {
	GC_STACK_BEGIN(&global_mark_stack);
	void **stack_head = (void**)start;
	while( stack_head < (void**)end ) {
		void *p = *stack_head++;
		gc_pheader *page = GC_GET_PAGE(p);
		if( !page || !INPAGE(p,page) ) continue;
#		ifdef GC_INTERIOR_POINTERS
		int bid = gc_allocator_get_block_interior(page, &p);
#		else
		int bid = gc_allocator_get_block_id(page, p);
#		endif
		if( bid >= 0 && gc_mark_block(page,bid) ) {
			GC_PUSH_GEN(p,page);
		}
	}
	GC_STACK_END();
}

// -------------------------  WRITE BARRIER ----------------------------------------------------------
//
// Marking runs while the program is running : it marks everything that was reachable when it started
// (snapshot at the beginning) and everything that gets allocated until it ends. For this to be true a
// pointer which is overwritten in the heap needs to be marked before being lost, since it might not
// have been visited yet. Only heap writes are concerned : roots and stacks are part of the snapshot.
//
// There must be no safepoint between the barrier and the corresponding write.

static struct {
	void **data;
	int count;
	int max;
	volatile unsigned int lock;
} gc_gray = {0};

static void gc_gray_lock() {
	int spin = 0;
	while( !atomic_mask_set(&gc_gray.lock,1) ) {
		if( ++spin < 1000 )
			GC_CPU_PAUSE();
		else
			hl_thread_yield();
	}
}

static void gc_gray_unlock() {
	atomic_mask_unset(&gc_gray.lock,1);
}

HL_API void hl_gc_barrier( void *slot ) {
	void *p = *(void**)slot;
	if( !p ) return;
	gc_pheader *page = GC_GET_PAGE(p);
	if( !page || !INPAGE(p,page) ) return;
	int bid = gc_allocator_get_block_id(page,p);
	if( bid < 0 || !gc_mark_block(page,bid) || !MEM_HAS_PTR(page->page_kind) ) return;
	gc_gray_lock();
	if( gc_gray.count == gc_gray.max ) {
		gc_gray.max = gc_gray.max ? gc_gray.max << 1 : 1024;
		gc_gray.data = (void**)realloc(gc_gray.data, sizeof(void*) * gc_gray.max);
		if( gc_gray.data == NULL ) out_of_memory("graystack");
	}
	gc_gray.data[gc_gray.count++] = p;
	gc_gray_unlock();
}

HL_API void hl_gc_barrier_range( void **slots, int count ) {
	while( count-- > 0 )
		hl_gc_barrier(slots++);
}

// move the blocks marked by the write barrier to the (empty) stack
static bool gc_gray_flush( gc_mstack *st ) {
	if( gc_gray.count == 0 ) return false;
	gc_gray_lock();
	int count = gc_gray.count;
	while( st->size <= count + 1 )
		hl_gc_mark_grow(st);
	memcpy(st->cur, gc_gray.data, count * sizeof(void*));
	st->cur += count;
	gc_gray.count = 0;
	gc_gray_unlock();
	return count > 0;
}

// -------------------------  MARKING CYCLE ----------------------------------------------------------

typedef enum {
	GC_IDLE,		// waiting for next cycle
	GC_MARKING,		// marking threads are running, write barrier is enabled
	GC_CLEARING,	// a marking thread is clearing the bits for the next cycle
	GC_FREEING,		// empty pages are being freed
} gc_phase;

static gc_phase gc_cycle = GC_IDLE;
static bool gc_marks_dirty = false;
static bool gc_concurrent = false;
static int gc_concurrent_threads = 1;
static double gc_cycle_time;
static double gc_cycle_pause[2];

HL_API double hl_sys_time( void );

static double gc_clock() {
#	ifdef HL_WIN
	static LARGE_INTEGER freq = {0};
	LARGE_INTEGER t;
	if( freq.QuadPart == 0 ) QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart / (double)freq.QuadPart;
#	else
	return hl_sys_time();
#	endif
}

// mark everything directly accessible, while the world is stopped
static void gc_mark_roots() {
	GC_STACK_BEGIN(&global_mark_stack);
	int i;
	// the remaining blocks of the slices are not marked
	gc_slice_gen++;
	// push roots
	for(i=0;i<gc_roots_count;i++) {
		void *p = *gc_roots[i];
		gc_pheader *page;
		if( !p ) continue;
		if( gc_remap.count ) {
			void *np = gc_remap_find(p);
			if( np ) *gc_roots[i] = p = np;
		}
		page = GC_GET_PAGE(p);
		if( !page || !INPAGE(p,page) ) continue; // the value was set to a not gc allocated ptr
		int bid = gc_allocator_get_block_id(page, p);
		if( bid >= 0 && gc_mark_block(page,bid) ) {
			GC_PUSH_GEN(p,page);
		}
	}

	GC_STACK_END();

	// scan threads stacks & registers
	for(i=0;i<gc_threads.count;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		while( true ) {
			int seq = t->gc_ctx_seq;
			if( seq & 1 ) continue;
			GC_MEMORY_BARRIER();
			gc_mark_stack(t->stack_cur,t->stack_top);
			gc_mark_stack(&t->gc_regs,(void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1));
			gc_mark_stack(&t->extra_stack_data,(void**)&t->extra_stack_data + t->extra_stack_size);
			GC_MEMORY_BARRIER();
			if( seq == t->gc_ctx_seq ) break;
		}
	}
}

static void gc_wait_mark_threads() {
	while( mark_threads_active )
		hl_semaphore_acquire(mark_threads_done);
}

// finish marking while the world is stopped, using all threads
static void gc_mark_flush_all() {
	gc_mstack *st = &global_mark_stack;
	int i;
	if( gc_mark_threads <= 1 )
		gc_flush_mark(st);
	else {
		gc_marking = true;
		gc_mark_workers = gc_mark_threads;
		gc_wait_mark_threads();
		gc_gray_flush(st);
		if( GC_STACK_COUNT(st) < 256 )
			gc_flush_mark(st);
		else
			gc_dispatch_mark(st, true);
		// wait threads to finish
		gc_wait_mark_threads();
		if( GC_STACK_COUNT(st) > 0 )
			hl_fatal("assert");
		gc_marking = false;
		for(i=0;i<gc_mark_threads;i++) {
			gc_mthread *t = &mark_threads[i];
			if( GC_STACK_COUNT(&t->stack) > 0 )
				hl_fatal("assert");
		}
	}
}

// -------------------------  VERIFY ----------------------------------------------------------
//
// HL_GC_VERIFY=1 : perform a complete marking when the cycle starts, and check when it ends that
// everything which was reachable has been marked. If not, some write barrier is missing. The freed
// blocks are also overwritten : this shows invalid accesses and ensures we don't follow old pointers
// from blocks which are allocated but not yet initialized.

typedef struct {
	gc_pheader *page;
	unsigned char *marks;
} gc_verify_page;
static gc_verify_page *gc_verify_pages;
static int gc_verify_count;

static void gc_verify_add_page( gc_pheader *p, int size ) {
	gc_verify_pages = (gc_verify_page*)realloc(gc_verify_pages, sizeof(gc_verify_page) * (gc_verify_count + 1));
	gc_verify_pages[gc_verify_count].page = p;
	gc_verify_pages[gc_verify_count].marks = p->mark_bmp;
	gc_verify_count++;
	p->mark_bmp = (unsigned char*)malloc(GC_BMP_SIZE(p->alloc.max_blocks));
	memcpy(p->mark_bmp, gc_verify_pages[gc_verify_count-1].marks, GC_BMP_SIZE(p->alloc.max_blocks));
}

// called after gc_mark_roots, since stacks can change for the threads that are blocking
static void gc_verify_start() {
	int i;
	gc_mstack *st = &global_mark_stack;
	int count = GC_STACK_COUNT(st);
	void **roots = (void**)malloc(count * sizeof(void*));
	memcpy(roots, st->cur - count, count * sizeof(void*));
	gc_verify_count = 0;
	gc_iter_pages(gc_verify_add_page);
	gc_mark_flush_all();
	memcpy(st->cur, roots, count * sizeof(void*));
	st->cur += count;
	free(roots);
	for(i=0;i<gc_verify_count;i++) {
		gc_verify_page *v = &gc_verify_pages[i];
		unsigned char *marks = v->page->mark_bmp;
		v->page->mark_bmp = v->marks;
		v->marks = marks;
	}
}

static void gc_verify_end( bool check ) {
	int i, bid, lost = 0;
	for(i=0;i<gc_verify_count;i++) {
		gc_pheader *p = gc_verify_pages[i].page;
		unsigned char *marks = gc_verify_pages[i].marks;
		for(bid=0;check && bid<p->alloc.max_blocks;bid++) {
			int mask = 1 << (bid&7);
			if( (marks[bid>>3] & mask) == 0 || (p->mark_bmp[bid>>3] & mask) != 0 ) continue;
			void **block = (void**)(p->base + bid * p->alloc.block_size);
			if( lost++ < 10 ) {
				printf("GC-VERIFY block %p kind %d size %d was not marked", block, p->page_kind, gc_allocator_fast_block_size(p,block));
				if( p->page_kind == MEM_KIND_DYNAMIC && *block ) {
					hl_type *t = (hl_type*)*block;
					printf(" type %d", t->kind); // hl_type_str can allocate
					if( t->kind == HOBJ ) uprintf(USTR(" %s"), t->obj->name);
				}
				printf("\n");
			}
			p->mark_bmp[bid>>3] |= mask;
		}
		free(marks);
	}
	gc_verify_count = 0;
	if( lost ) {
		printf("GC-VERIFY %d blocks lost\n", lost);
		fflush(stdout);
	}
}

// stop using mark threads and forget the current cycle, while the world is stopped
static void gc_cycle_cancel() {
	if( gc_cycle == GC_IDLE ) return;
	if( gc_cycle == GC_MARKING ) {
		gc_mark_cancel = true;
		gc_wait_mark_threads();
		gc_mark_cancel = false;
		gc_gray.count = 0;
		gc_set_marking(false);
		if( gc_verify ) gc_verify_end(false);
		gc_marks_dirty = true;
	} else
		gc_wait_mark_threads();
	gc_cycle = GC_IDLE;
}

static void gc_mark_swap() {
	gc_swap_marks();
	gc_marks_dirty = true;
	// all pages needs to be flushed and might be freed : they can't be owned
	gc_slice_gen++;
}

// complete marking while the world is stopped
static void gc_mark() {
	gc_cycle_cancel();
	if( gc_marks_dirty ) gc_clear_marks();
	gc_mark_roots();
	gc_mark_flush_all();
	gc_mark_swap();
	gc_allocator_after_mark();
	gc_flush_empty_pages(-1);
}

static void gc_start_clear_marks() {
	gc_mthread *t = &mark_threads[0];
	gc_cycle = GC_CLEARING;
	gc_marks_dirty = false;
	if( !atomic_mask_set(&mark_threads_active,1) ) hl_fatal("assert");
	t->clear_marks = true;
	hl_semaphore_release(t->ready);
	t->has_work = 1;
}

static void gc_cycle_start() {
	gc_cycle_time = gc_clock();
	gc_stats.last_mark = gc_stats.total_allocated;
	gc_stats.last_mark_allocs = gc_stats.allocation_count;
	gc_stop_world(true);
	gc_set_marking(true);
	gc_mark_roots();
	if( gc_verify ) gc_verify_start();
	gc_stop_world(false);
	gc_cycle_pause[0] = gc_clock() - gc_cycle_time;
	gc_cycle = GC_MARKING;
	gc_mark_workers = gc_concurrent_threads;
	gc_dispatch_mark(&global_mark_stack, true);
}

static void gc_cycle_end() {
	double time = gc_clock();
	gc_stop_world(true);
	gc_mark_flush_all();
	gc_set_marking(false);
	if( gc_verify ) gc_verify_end(true);
	gc_mark_swap();
	gc_stop_world(false);
	gc_cycle_pause[1] = gc_clock() - time;
	gc_start_clear_marks();
	gc_allocator_after_mark();
	gc_stats.mark_count++;
	gc_stats.mark_time += gc_cycle_pause[0] + gc_cycle_pause[1];
	if( gc_flags & GC_PROFILE )
		printf("GC-PROFILE %d\n\tconcurrent-time %.3g\n\tstart-pause %.3gms\n\tend-pause %.3gms\n\ttotal-pause-time %.3g\n",
			gc_stats.mark_count,
			gc_clock() - gc_cycle_time,
			gc_cycle_pause[0] * 1000,
			gc_cycle_pause[1] * 1000,
			gc_stats.mark_time
		);
}

static void count_free_memory( gc_pheader *page, int size ) {
	gc_stats.free_memory += gc_free_memory(page);
}

static void gc_major() {
	if( gc_flags & GC_PROFILE_MEM ) {
		double gc_mem = gc_stats.mark_bytes;
		int i;
		gc_mem += gc_allocator_private_memory();
		gc_mem += global_mark_stack.size * sizeof(void*);
		for(i=0;i<gc_mark_threads;i++) {
			gc_mthread *t = &mark_threads[i];
			gc_mem += t->stack.size * sizeof(void*);
		}
		int pages = gc_stats.pages_count;
		gc_pheader *p = gc_free_pheaders;
		while( p ) {
			pages++;
			p = p->next_page;
		}
		gc_mem += sizeof(gc_pheader) * pages;
		gc_mem += sizeof(void*) * gc_roots_max;
		gc_mem += (sizeof(void*) + sizeof(hl_thread_info)) * gc_threads.count;
		for(i=0;i<(1<<GC_LEVEL0_BITS);i++) {
			void *v = hl_gc_page_map[i];
			if( v != gc_level1_null )
				gc_mem += sizeof(void*) * (1<<GC_LEVEL1_BITS);
		}
		gc_mem += gc_stats.pages_total_memory;
		gc_stats.free_memory = 0;
		gc_iter_pages(count_free_memory);
		printf("GC-PROFILE-MEM %.2fMB total, %.2f%% free %.2f%% gc\n", gc_mem / (1024.0 * 1024.0), (gc_stats.free_memory * 100.0 / gc_mem), (gc_mem - gc_stats.pages_total_memory) * 100.0 / gc_mem);
	}

	double time = gc_clock(), dt;
	gc_stats.last_mark = gc_stats.total_allocated;
	gc_stats.last_mark_allocs = gc_stats.allocation_count;
	gc_stop_world(true);
	gc_mark();
	gc_stop_world(false);
	dt = gc_clock() - time;
	gc_stats.mark_count++;
	gc_stats.mark_time += dt;
	if( gc_flags & GC_PROFILE ) {
		printf("GC-PROFILE %d\n\tmark-time %.3g\n\talloc-time %.3g\n\ttotal-mark-time %.3g\n\ttotal-alloc-time %.3g\n\tallocated %d (%dKB)\n",
			gc_stats.mark_count,
			dt,
			(gc_stats.alloc_time - last_profile.alloc_time)/1000.,
			gc_stats.mark_time,
			gc_stats.alloc_time/1000.,
			(int)(gc_stats.allocation_count - last_profile.allocation_count),
			(int)((gc_stats.total_allocated - last_profile.total_allocated)>>10)
		);
		last_profile.allocation_count = gc_stats.allocation_count;
		last_profile.alloc_time = gc_stats.alloc_time;
		last_profile.total_allocated = gc_stats.total_allocated;
	}
}

HL_API void hl_gc_major() {
	gc_global_lock(true);
	gc_major();
	gc_global_lock(false);
}

HL_API bool hl_is_gc_ptr( void *ptr ) {
	gc_pheader *page = GC_GET_PAGE(ptr);
	if( !page || !INPAGE(ptr,page) ) return false;
	int bid = gc_allocator_get_block_id(page, ptr);
	if( bid < 0 ) return false;
	//if( page->bmp && page->next_block == page->first_block && (page->bmp[bid>>3]&(1<<(bid&7))) == 0 ) return false;
	return true;
}

HL_API int hl_gc_get_memsize( void *ptr ) {
	gc_pheader *page = GC_GET_PAGE(ptr);
	if( !page || !INPAGE(ptr,page) ) return -1;
	return gc_allocator_fast_block_size(page,ptr);
}


static bool gc_is_active = true;

static void gc_check_mark() {
	int64 m = gc_stats.total_allocated - gc_stats.last_mark;
	int64 b = gc_stats.allocation_count - gc_stats.last_mark_allocs;
	bool need_mark = m > gc_stats.pages_total_memory * gc_mark_threshold || b > gc_stats.pages_blocks * gc_mark_threshold;
	switch( gc_cycle ) {
	case GC_MARKING:
		if( mark_threads_active ) {
			// we are allocating too fast : wait for the marking to end
			if( need_mark ) gc_cycle_end();
			return;
		}
		// new blocks marked by the write barrier
		if( gc_gray_flush(&global_mark_stack) ) {
			gc_dispatch_mark(&global_mark_stack, true);
			return;
		}
		gc_cycle_end();
		return;
	case GC_CLEARING:
		if( mark_threads_active ) return;
		gc_cycle = GC_FREEING;
		return;
	case GC_FREEING:
		if( gc_flush_empty_pages(256) && !need_mark ) return;
		gc_cycle = GC_IDLE;
		return;
	default:
		break;
	}
	if( (gc_flags & GC_FORCE_MAJOR) && gc_is_active )
		gc_major();
	else if( need_mark && gc_is_active ) {
		if( !gc_concurrent || (gc_flags & GC_NO_CONCURRENT) || gc_remap.count )
			gc_major();
		else if( gc_marks_dirty )
			gc_start_clear_marks();
		else
			gc_cycle_start();
	}
}

// the JIT code can only compare with some memory which is close to it
HL_API void hl_gc_add_marking_limit( unsigned int *limit ) {
	gc_global_lock(true);
	gc_marking_limits = (unsigned int**)realloc(gc_marking_limits, sizeof(void*) * (gc_marking_limits_count + 1));
	if( gc_marking_limits == NULL ) out_of_memory("limits");
	gc_marking_limits[gc_marking_limits_count++] = limit;
	*limit = hl_gc_marking ? 0 : 0xFFFFFFFF;
	gc_global_lock(false);
}

HL_API void hl_gc_set_concurrent( bool b ) {
	gc_global_lock(true);
	if( gc_mark_threads <= 1 ) b = false;
#	ifndef HL_CONSOLE
	char *env = getenv("HL_GC_CONCURRENT");
	if( env ) {
		gc_concurrent_threads = atoi(env);
		if( gc_concurrent_threads < 1 ) b = false;
	}
#	endif
	if( gc_concurrent_threads > gc_mark_threads ) gc_concurrent_threads = gc_mark_threads;
	gc_concurrent = b;
	gc_global_lock(false);
}

static int gc_default_mark_threads() {
	int n = 0;
#	if defined(HL_WIN)
	SYSTEM_INFO inf;
	GetSystemInfo(&inf);
	n = (int)inf.dwNumberOfProcessors;
#	elif defined(_SC_NPROCESSORS_ONLN)
	n = (int)sysconf(_SC_NPROCESSORS_ONLN);
#	endif
	if( n <= 0 ) n = 4;
	if( n > GC_MAX_MARK_THREADS ) n = GC_MAX_MARK_THREADS;
	return n;
}

static void mark_thread_main( void *param ) {
	int index = (int)(int_val)param;
	gc_mthread *inf = &mark_threads[index];
	while( true ) {
		// spinwait a bit before sleeping, so we can get delivered extra work
		// without a costly sleep/wakeup phase
		int spin = gc_mark_spin;
		while( !inf->has_work && gc_marking && spin-- > 0 )
			GC_CPU_PAUSE();
		hl_semaphore_acquire(inf->ready);
		inf->has_work = 0;
		if( inf->clear_marks ) {
			inf->clear_marks = false;
			gc_clear_marks();
		} else {
			do {
				inf->mark_count += gc_flush_mark(&inf->stack);
			} while( !gc_mark_cancel && gc_gray_flush(&inf->stack) );
		}
		if( !atomic_mask_unset(&mark_threads_active, 1 << index) ) hl_fatal("assert");
		if( mark_threads_active == 0 ) hl_semaphore_release(mark_threads_done);
	}
}

HL_API int hl_gc_get_mark_threads( hl_thread **tids ) {
	if( gc_mark_threads <= 1 )
		return 0;
	if( tids == NULL )
		return gc_mark_threads;
	for( int i = 0; i < gc_mark_threads; i++ ) {
		tids[i] = mark_threads[i].tid;
	}
	return gc_mark_threads;
}

static void hl_gc_init() {
	int i;
	for(i=0;i<1<<GC_LEVEL0_BITS;i++)
		hl_gc_page_map[i] = gc_level1_null;
	gc_allocator_init();
#	ifndef HL_CONSOLE
	if( getenv("HL_GC_PROFILE") )
		gc_flags |= GC_PROFILE;
	if( getenv("HL_GC_PROFILE_MEM") )
		gc_flags |= GC_PROFILE_MEM;
	if( getenv("HL_DUMP_MEMORY") )
		gc_flags |= GC_DUMP_MEM;
	if( getenv("HL_GC_VERIFY") )
		gc_verify = atoi(getenv("HL_GC_VERIFY"));
#	endif
	memset(&gc_threads,0,sizeof(gc_threads));
#	ifdef HL_THREADS
	hl_add_root(&gc_threads.global_lock);
	hl_add_root(&gc_threads.exclusive_lock);
	hl_add_root(&mark_threads_done);
#	endif
	gc_threads.global_lock = hl_mutex_alloc(false);
	gc_threads.exclusive_lock = hl_mutex_alloc(false);
#	ifdef HL_THREADS
	mark_threads_done = hl_semaphore_alloc(0);
	gc_mark_threads = gc_default_mark_threads();
	gc_concurrent_threads = gc_mark_threads >> 2;
	if( gc_concurrent_threads < 1 ) gc_concurrent_threads = 1;
	char *nthreads = getenv("HL_GC_THREADS");
	if( nthreads ) {
		gc_mark_threads = atoi(nthreads);
		if( gc_mark_threads < 1 ) gc_mark_threads = 1;
		if( gc_mark_threads > GC_MAX_MARK_THREADS ) gc_mark_threads = GC_MAX_MARK_THREADS;
	}
	if( gc_mark_threads > 1 ) {
		for(int i=0;i<gc_mark_threads;i++) {
			gc_mthread *t = &mark_threads[i];
			hl_add_root(&t->ready);
			t->ready = hl_semaphore_alloc(0);
			t->tid = hl_thread_start(mark_thread_main, (void*)(int_val)i, false);
		}
	}
#	endif
}

static void hl_gc_free() {
#	ifdef HL_THREADS
	gc_cycle_cancel();
	hl_remove_root(&gc_threads.global_lock);
#	endif
}

// ---- UTILITIES ----------------------

HL_API bool hl_is_blocking() {
	hl_thread_info *t = current_thread;
	// when called from a non GC thread, tells if the main thread is blocking
	if( t == NULL ) {
		if( gc_threads.count == 0 )
			return false;
		t = gc_threads.threads[0];
	}
	return t->gc_blocking > 0;
}

HL_API void hl_blocking( bool b ) {
	hl_thread_info *t = current_thread;
	if( !t )
		return; // allow hl_blocking in non-GC threads
	if( b ) {
#		ifdef HL_THREADS
		if( t->gc_blocking == 0 ) {
			gc_save_context(t,&b,GC_RETURN_PC,GC_RETURN_SP);
			GC_MEMORY_BARRIER();
		}
#		endif
		t->gc_blocking++;
	} else if( t->gc_blocking == 0 )
		hl_error("Unblocked thread");
	else {
		t->gc_blocking--;
		if( t->gc_blocking == 0 ) {
			GC_MEMORY_BARRIER();
			if( gc_threads.stopping_world ) {
				gc_global_lock(true);
				gc_global_lock(false);
			}
			GC_ACQUIRE_BARRIER();
		}
	}
}

HL_API void hl_gc_safepoint() {
	hl_thread_info *t = current_thread;
	if( !t )
		return; // allow hl_gc_safepoint in non-GC threads
	if( t->gc_blocking == 0 && gc_threads.stopping_world ) {
#		ifdef HL_THREADS
		gc_save_context(t,&t,NULL,NULL);
#		endif
		gc_global_lock(true);
		gc_global_lock(false);
	}
}

void hl_cache_free();
void hl_cache_init();

void hl_global_init() {
	hl_gc_init();
	hl_cache_init();
}

void hl_global_free() {
	hl_cache_free();
	hl_gc_free();
}

struct hl_alloc_block {
	int size;
	hl_alloc_block *next;
	unsigned char *p;
};

void hl_alloc_init( hl_alloc *a ) {
	a->cur = NULL;
}

void *hl_malloc( hl_alloc *a, int size ) {
	hl_alloc_block *b = a->cur;
	void *p;
	if( !size ) return NULL;
	size += hl_pad_size(size,&hlt_dyn);
	if( b == NULL || b->size <= size ) {
		int alloc = size < 4096-(int)sizeof(hl_alloc_block) ? 4096-(int)sizeof(hl_alloc_block) : size;
		b = (hl_alloc_block *)malloc(sizeof(hl_alloc_block) + alloc);
		if( b == NULL ) out_of_memory("malloc");
		b->p = ((unsigned char*)b) + sizeof(hl_alloc_block);
		b->size = alloc;
		b->next = a->cur;
		a->cur = b;
	}
	p = b->p;
	b->p += size;
	b->size -= size;
	return p;
}

void *hl_zalloc( hl_alloc *a, int size ) {
	void *p = hl_malloc(a,size);
	if( p ) MZERO(p,size);
	return p;
}

void hl_free( hl_alloc *a ) {
	hl_alloc_block *b = a->cur;
	int_val prev = 0;
	int size = 0;
	while( b ) {
		hl_alloc_block *n = b->next;
		size = (int)(b->p + b->size - ((unsigned char*)b));
		prev = (int_val)b;
		free(b);
		b = n;
	}
	// check if our allocator was not part of the last free block
	if( (int_val)a < prev || (int_val)a > prev+size )
		a->cur = NULL;
}

HL_PRIM void *hl_alloc_executable_memory( int size ) {
#ifdef __APPLE__
#  	ifndef MAP_ANONYMOUS
#     		define MAP_ANONYMOUS MAP_ANON
#       endif
#endif
#if defined(HL_WIN) && defined(HL_64)
	static char *jit_address = (char*)0x000076CA9F000000;
	void *ptr;
retry_jit_alloc:
	ptr = VirtualAlloc(jit_address,size,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
	if( !ptr ) {
		jit_address = (char*)(((int_val)jit_address)>>1); // fix for Win7 - will eventually reach NULL
		goto retry_jit_alloc;
	}
	jit_address += size + ((-size) & (GC_PAGE_SIZE - 1));
	return ptr;
#elif defined(HL_WIN)
	void *ptr = VirtualAlloc(NULL,size,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
	return ptr;
#elif defined(HL_OS)
	return malloc(size);
#elif defined(HL_CONSOLE)
	return NULL;
#else
	void *p;
	int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#	if defined(__APPLE__) && defined(__aarch64__)
	// requires the com.apple.security.cs.allow-jit entitlement
#		ifndef MAP_JIT
#			define MAP_JIT 0x800
#		endif
	flags |= MAP_JIT;
#	endif
	p = mmap(NULL,size,PROT_READ|PROT_WRITE|PROT_EXEC,flags,-1,0);
	if( p == MAP_FAILED ) return NULL;
#	if defined(__APPLE__) && defined(__aarch64__)
	// writable until hl_flush_executable_memory
	pthread_jit_write_protect_np(false);
#	endif
	return p;
#endif
}

HL_PRIM void hl_flush_executable_memory( void *code, int size ) {
#if defined(__GNUC__) || defined(__clang__)
	__builtin___clear_cache((char*)code, (char*)code + size);
#endif
#if defined(__APPLE__) && defined(__aarch64__)
	pthread_jit_write_protect_np(true);
#endif
}

HL_PRIM void hl_free_executable_memory( void *c, int size ) {
	int i, count = 0;
	if( c == NULL ) return;
	// the marking limits are stored with the code
	gc_global_lock(true);
	for(i=0;i<gc_marking_limits_count;i++) {
		unsigned char *limit = (unsigned char*)gc_marking_limits[i];
		if( limit < (unsigned char*)c || limit >= (unsigned char*)c + size )
			gc_marking_limits[count++] = gc_marking_limits[i];
	}
	gc_marking_limits_count = count;
	gc_global_lock(false);
#if defined(HL_WIN)
	VirtualFree(c,0,MEM_RELEASE);
#elif !defined(HL_CONSOLE)
	munmap(c, size);
#endif
}

#if defined(HL_CONSOLE)
void *sys_alloc_align( int size, int align );
void sys_free_align( void *ptr, int size );
#elif !defined(HL_WIN)
static void *base_addr = (void*)0x40000000;
typedef struct _pextra pextra;
struct _pextra {
	void *page_ptr;
	void *base_ptr;
	pextra *next;
};
static pextra *extra_pages = NULL;
#define EXTRA_SIZE (GC_PAGE_SIZE + (4<<10))
#endif

static void *gc_alloc_page_memory( int size ) {
#if defined(HL_WIN)
#	if defined(GC_DEBUG) && defined(HL_64)
#		define STATIC_ADDRESS
#	endif
#	ifdef STATIC_ADDRESS
	// force out of 32 bits addresses to check loss of precision
	static char *start_address = (char*)0x100000000;
#	else
	static void *start_address = NULL;
#	endif
	void *ptr = VirtualAlloc(start_address,size,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#	ifdef STATIC_ADDRESS
	if( ptr == NULL && start_address ) {
		start_address = NULL;
		return gc_alloc_page_memory(size);
	}
	start_address += size + ((-size) & (GC_PAGE_SIZE - 1));
#	endif
	return ptr;
#elif defined(HL_CONSOLE)
	return sys_alloc_align(size, GC_PAGE_SIZE);
#elif defined(HL_EMSCRIPTEN)
	return emscripten_builtin_memalign(GC_PAGE_SIZE, size);
#else
	static int recursions = 0;
	int i = 0;
	while( gc_will_collide(base_addr,size) ) {
		base_addr = (char*)base_addr + GC_PAGE_SIZE;
		i++;
		// most likely our hashing creates too many collisions
		if( i >= 1 << (GC_LEVEL0_BITS + GC_LEVEL1_BITS + 2) )
			return NULL;
	}
	void *ptr = mmap(base_addr,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
	if( ptr == (void*)-1 )
		return NULL;
	if( ((int_val)ptr) & (GC_PAGE_SIZE-1) ) {
		munmap(ptr,size);
		if( recursions >= 5 ) {
			ptr = mmap(base_addr,size+EXTRA_SIZE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
			int offset = (int)((int_val)ptr) & (GC_PAGE_SIZE-1);
			void *aligned = (char*)ptr + (GC_PAGE_SIZE - offset);
			pextra *inf = (pextra*)( (char*)ptr + size + EXTRA_SIZE - sizeof(pextra));
			inf->page_ptr = aligned;
			inf->base_ptr = ptr;
			inf->next = extra_pages;
			extra_pages = inf;
			return aligned;
		}
		void *tmp;
		int tmp_size = (int)((int_val)ptr - (int_val)base_addr);
		if( tmp_size > 0 ) {
			base_addr = (void*)((((int_val)ptr) & ~(GC_PAGE_SIZE-1)) + GC_PAGE_SIZE);
			tmp = ptr;
		} else {
			base_addr = (void*)(((int_val)ptr) & ~(GC_PAGE_SIZE-1));
			tmp = NULL;
		}
		if( tmp ) tmp = mmap(tmp,tmp_size,PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
		recursions++;
		ptr = gc_alloc_page_memory(size);
		recursions--;
		if( tmp ) munmap(tmp,tmp_size);
		return ptr;
	}
	base_addr = (char*)ptr+size;
	return ptr;
#endif
}

static void gc_free_page_memory( void *ptr, int size ) {
#ifdef HL_WIN
	VirtualFree(ptr, 0, MEM_RELEASE);
#elif defined(HL_CONSOLE)
	sys_free_align(ptr,size);
#elif defined(HL_EMSCRIPTEN)
	emscripten_builtin_free(ptr);
#else
	pextra *e = extra_pages, *prev = NULL;
	while( e ) {
		if( e->page_ptr == ptr ) {
			if( prev )
				prev->next = e->next;
			else
				extra_pages = e->next;
			munmap(e->base_ptr, size + EXTRA_SIZE);
			return;
		}
		prev = e;
		e = e->next;
	}
	munmap(ptr,size);
#endif
}

vdynamic *hl_alloc_dynamic( hl_type *t ) {
	vdynamic *d = (vdynamic*)hl_gc_alloc_gen(t, sizeof(vdynamic), (hl_is_ptr(t) ? (t->kind == HSTRUCT ? MEM_KIND_RAW : MEM_KIND_DYNAMIC) : MEM_KIND_NOPTR) | MEM_ZERO);
	d->t = t;
	return d;
}

#ifndef HL_64
#	define DYN_PAD	0,
#else
#	define DYN_PAD
#endif

static const vdynamic vdyn_true = { &hlt_bool, DYN_PAD {true} };
static const vdynamic vdyn_false = { &hlt_bool, DYN_PAD {false} };

vdynamic *hl_alloc_dynbool( bool b ) {
	return (vdynamic*)(b ? &vdyn_true : &vdyn_false);
}


vdynamic *hl_alloc_obj( hl_type *t ) {
	vobj *o;
	int i;
	hl_runtime_obj *rt = t->obj->rt;
	if( rt == NULL || rt->methods == NULL ) rt = hl_get_obj_proto(t);
	if( t->kind == HSTRUCT ) {
		o = (vobj*)hl_gc_alloc_gen(t, rt->size, (rt->hasPtr ? MEM_KIND_RAW : MEM_KIND_NOPTR) | MEM_ZERO);
	} else {
		o = (vobj*)hl_gc_alloc_gen(t, rt->size, (rt->hasPtr ? MEM_KIND_DYNAMIC : MEM_KIND_NOPTR) | MEM_ZERO);
		o->t = t;
	}
	for(i=0;i<rt->nbindings;i++) {
		hl_runtime_binding *b = rt->bindings + i;
		*(void**)(((char*)o) + rt->fields_indexes[b->fid]) = b->closure ? hl_alloc_closure_ptr(b->closure,b->ptr,o) : b->ptr;
	}
	return (vdynamic*)o;
}

vdynobj *hl_alloc_dynobj() {
	vdynobj *o = (vdynobj*)hl_gc_alloc_gen(&hlt_dynobj,sizeof(vdynobj),MEM_KIND_DYNAMIC | MEM_ZERO);
	o->t = &hlt_dynobj;
	return o;
}

vvirtual *hl_alloc_virtual( hl_type *t ) {
	vvirtual *v = (vvirtual*)hl_gc_alloc(t, t->virt->dataSize + sizeof(vvirtual) + sizeof(void*) * t->virt->nfields);
	void **fields = (void**)(v + 1);
	char *vdata = (char*)(fields + t->virt->nfields);
	int i;
	v->t = t;
	v->value = NULL;
	v->next = NULL;
	for(i=0;i<t->virt->nfields;i++)
		fields[i] = (char*)v + t->virt->indexes[i];
	MZERO(vdata,t->virt->dataSize);
	return v;
}

HL_API void hl_gc_stats( double *total_allocated, double *allocation_count, double *current_memory ) {
	*total_allocated = (double)gc_stats.total_allocated;
	*allocation_count = (double)gc_stats.allocation_count;
	*current_memory = (double)gc_stats.pages_total_memory;
}

HL_API void hl_gc_world( bool stop );

HL_API void hl_gc_enable( bool b ) {
	if( !b ) hl_gc_world(true); // also stop marking
	gc_is_active = b;
	if( !b ) hl_gc_world(false);
}

HL_API int hl_gc_get_flags() {
	return gc_flags;
}

HL_API void hl_gc_set_flags( int f ) {
	gc_flags = f;
}

HL_API void hl_set_thread_flags( int flags, int mask ) {
	hl_thread_info *t = hl_get_thread();
	t->flags = (t->flags & ~mask) | flags;
}

HL_API void hl_gc_profile( bool b ) {
	if( b )
		gc_flags |= GC_PROFILE;
	else
		gc_flags &= ~GC_PROFILE;
}

static FILE *fdump;
static void fdump_i( int i ) {
	fwrite(&i,1,4,fdump);
}
static void fdump_p( void *p ) {
	fwrite(&p,1,sizeof(void*),fdump);
}
static void fdump_d( void *p, int size ) {
	fwrite(p,1,size,fdump);
}

static hl_types_dump gc_types_dump = NULL;
HL_API void hl_gc_set_dump_types( hl_types_dump tdump ) {
	gc_types_dump = tdump;
}

static void gc_dump_block( void *block, int size ) {
	fdump_p(block);
	fdump_i(size);
}

static void gc_dump_block_ptr( void *block, int size ) {
	fdump_p(block);
	fdump_i(size);
	if( size >= (int)sizeof(void*) ) fdump_p(*(void**)block);
}

static void gc_dump_page( gc_pheader *p, int private_data ) {
	fdump_p(p->base);
	fdump_i(p->page_kind);
	fdump_i(p->page_size);
	fdump_i(private_data);
	if( p->page_kind & MEM_KIND_NOPTR ) {
		gc_iter_live_blocks(p, gc_dump_block_ptr); // only dump type
		fdump_p(NULL);
	} else {
		gc_iter_live_blocks(p,gc_dump_block);
		fdump_p(NULL);
		fdump_d(p->base, p->page_size);
	}
}

HL_API void hl_gc_dump_memory( const char *filename ) {
	int i;
	gc_global_lock(true);
	gc_stop_world(true);
	gc_mark();
	fdump = fopen(filename,"wb");
	if( fdump == NULL ) {
		gc_stop_world(false);
		gc_global_lock(false);
		hl_error("Failed to open file");
		return;
	}

	// header
	fdump_d("HMD1",4);
	fdump_i(((sizeof(void*) == 8)?1:0) | ((sizeof(bool) == 4)?2:0));

	// pages
	int page_count, private_data;
	gc_get_stats(&page_count, &private_data);

	// all mallocs
	private_data += sizeof(gc_pheader) * page_count;
	private_data += sizeof(void*) * gc_roots_max;
	private_data += gc_threads.count * (sizeof(void*) + sizeof(hl_thread_info));
	for(i=0;i<1<<GC_LEVEL0_BITS;i++)
		if( hl_gc_page_map[i] != gc_level1_null )
			private_data += sizeof(void*) * (1<<GC_LEVEL1_BITS);

	fdump_i(private_data);
	int msize = global_mark_stack.size;
	for(i=0;i<GC_MAX_MARK_THREADS;i++)
		msize += mark_threads[i].stack.size;
	fdump_i(msize); // keep separate
	fdump_i(page_count);
	gc_iter_pages(gc_dump_page);

	// roots
	fdump_i(gc_roots_count);
	for(i=0;i<gc_roots_count;i++)
		fdump_p(*gc_roots[i]);
	// stacks
	fdump_i(gc_threads.count);
	for(i=0;i<gc_threads.count;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		fdump_p(t->stack_top);
		int size = (int)((void**)t->stack_top - (void**)t->stack_cur);
		fdump_i(size);
		fdump_d(t->stack_cur,size*sizeof(void*));
	}
	// types
#	define fdump_t(t)	fdump_i(t.kind); fdump_p(&t);
	fdump_t(hlt_i32);
	fdump_t(hlt_i64);
	fdump_t(hlt_f32);
	fdump_t(hlt_f64);
	fdump_t(hlt_dyn);
	fdump_t(hlt_array);
	fdump_t(hlt_bytes);
	fdump_t(hlt_dynobj);
	fdump_t(hlt_bool);
	fdump_i(-1);
	if( gc_types_dump ) gc_types_dump(fdump_d);
	fclose(fdump);
	fdump = NULL;
	gc_stop_world(false);
	gc_global_lock(false);
}

typedef struct {
	hl_type *t;
	int count;
	int page_kinds;
	varray *arr;
	int index;
} gc_live_obj;
static gc_live_obj live_obj;

static void gc_count_live_block( void *block, int size ) {
	if( size < (int)sizeof(void*) ) return;
	hl_type *t = *(hl_type **)block;
	if( t != live_obj.t ) return;
	live_obj.count++;
	if( live_obj.index < live_obj.arr->size ) {
		hl_aptr(live_obj.arr, vdynamic*)[live_obj.index] = hl_make_dyn(&block, live_obj.t);
		live_obj.index++;
	}
}

static void gc_count_live_page( gc_pheader *p, int private_data ) {
	if( (1 << p->page_kind) & live_obj.page_kinds )
		gc_iter_live_blocks(p, gc_count_live_block);
}

static struct {
	void (*callback)( void *block, int size, int kind, void *ctx );
	void *ctx;
	int kind;
} live_iter;

static void gc_iter_live_block( void *block, int size ) {
	live_iter.callback(block, size, live_iter.kind, live_iter.ctx);
}

static void gc_iter_live_page( gc_pheader *p, int private_data ) {
	live_iter.kind = p->page_kind;
	gc_iter_live_blocks(p, gc_iter_live_block);
}

HL_API void hl_gc_iter_live( void (*callback)( void *block, int size, int kind, void *ctx ), void *ctx ) {
	gc_global_lock(true);
	gc_major();
	gc_stop_world(true);
	live_iter.callback = callback;
	live_iter.ctx = ctx;
	gc_iter_pages(gc_iter_live_page);
	gc_stop_world(false);
	gc_global_lock(false);
}


HL_API void hl_gc_world( bool stop ) {
	if( stop ) {
		gc_global_lock(true);
		gc_stop_world(true);
		gc_cycle_cancel(); // allow to modify memory without write barrier
	} else {
		gc_stop_world(false);
		gc_global_lock(false);
	}
}

HL_API int hl_gc_other_stacks( void **ranges, int max ) {
	int n = 0;
	for(int i=0;i<gc_threads.count && n < max;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		if( t == current_thread ) continue;
		ranges[n * 2] = t->stack_cur;
		ranges[n * 2 + 1] = t->stack_top;
		n++;
	}
	return n;
}

HL_API void ***hl_gc_get_roots( int *count ) {
	*count = gc_roots_count;
	return gc_roots;
}


typedef struct {
	void *start;
	void *end;
	int index;
} gc_range;

static int gc_range_cmp( const void *a, const void *b ) {
	char *pa = (char*)((gc_range*)a)->start, *pb = (char*)((gc_range*)b)->start;
	return pa < pb ? -1 : pa > pb ? 1 : 0;
}

static int gc_range_find( gc_range *r, int count, void *p ) {
	int min = 0, max = count;
	while( min < max ) {
		int mid = (min + max) >> 1;
		if( (char*)p < (char*)r[mid].start )
			max = mid;
		else if( (char*)p >= (char*)r[mid].end )
			min = mid + 1;
		else
			return r[mid].index;
	}
	return -1;
}

static int gc_stack_find( void **start, void **end, gc_range *r, int count ) {
	while( start < end ) {
		int i = gc_range_find(r, count, *start++);
		if( i >= 0 ) return i;
	}
	return -1;
}

HL_API int hl_gc_stacks_find( void **blocks, int *sizes, int count, void *skip_start, void *skip_end, void *stack_limit, void *regs, int regs_size ) {
	gc_range *r = (gc_range*)malloc(sizeof(gc_range) * (count + 1));
	int found = -1;
	for(int i=0;i<count;i++) {
		r[i].start = blocks[i];
		r[i].end = (char*)blocks[i] + sizes[i];
		r[i].index = i;
	}
	qsort(r, count, sizeof(gc_range), gc_range_cmp);
	gc_global_lock(true);
	gc_stop_world(true);
	for(int i=0;i<gc_threads.count && found < 0;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		if( t == current_thread && stack_limit ) {
			void **start = (void**)stack_limit;
			if( skip_start && skip_start >= (void*)start && skip_end <= t->stack_top ) {
				found = gc_stack_find(start, (void**)skip_start, r, count);
				start = (void**)skip_end;
			}
			if( found < 0 ) found = gc_stack_find(start, (void**)t->stack_top, r, count);
			if( found < 0 ) found = gc_stack_find((void**)regs, (void**)((char*)regs + regs_size), r, count);
			continue;
		}
		found = gc_stack_find((void**)t->stack_cur, (void**)t->stack_top, r, count);
		if( found < 0 ) found = gc_stack_find((void**)&t->gc_regs, (void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*)), r, count);
		if( found < 0 ) found = gc_stack_find((void**)&t->extra_stack_data, (void**)&t->extra_stack_data + t->extra_stack_size, r, count);
	}
	gc_stop_world(false);
	gc_global_lock(false);
	free(r);
	return found;
}


static unsigned int gc_remap_hash( void *p ) {
	uint64 h = (uint64)(int_val)p;
	h ^= h >> 29;
	h *= 0xbf58476d1ce4e5b9ULL;
	h ^= h >> 32;
	return (unsigned int)h;
}

static void *gc_remap_find( void *p ) {
	unsigned int i = gc_remap_hash(p) & (gc_remap.size - 1);
	while( true ) {
		void *k = gc_remap.olds[i];
		if( k == p ) return gc_remap.news[i];
		if( k == NULL ) return NULL;
		i = (i + 1) & (gc_remap.size - 1);
	}
}

static void gc_remap_set( void *old_block, void *new_block ) {
	unsigned int i = gc_remap_hash(old_block) & (gc_remap.size - 1);
	while( gc_remap.olds[i] && gc_remap.olds[i] != old_block ) i = (i + 1) & (gc_remap.size - 1);
	if( !gc_remap.olds[i] ) gc_remap.count++;
	gc_remap.olds[i] = old_block;
	gc_remap.news[i] = new_block;
}

static void gc_remap_grow( int count ) {
	int osize = gc_remap.size;
	void **olds = gc_remap.olds, **news = gc_remap.news;
	int size = osize ? osize : 256;
	while( count * 2 > size ) size <<= 1;
	if( size == osize ) return;
	gc_remap.size = size;
	gc_remap.count = 0;
	gc_remap.olds = (void**)calloc(gc_remap.size, sizeof(void*));
	gc_remap.news = (void**)malloc(sizeof(void*) * gc_remap.size);
	for(int i=0;i<osize;i++)
		if( olds[i] ) gc_remap_set(olds[i], news[i]);
	free(olds);
	free(news);
}

HL_API void hl_gc_remap_reserve( int count ) {
	gc_remap_grow(gc_remap.count + count);
}

HL_API void hl_gc_remap_add( void *old_block, void *new_block ) {
	if( (gc_remap.count + 1) * 2 > gc_remap.size )
		gc_remap_grow(gc_remap.count + 1);
	gc_remap_set(old_block, new_block);
}

static struct {
	hl_type **types;
	void (**hooks)( void * );
	int count;
	void **values;
	int *kinds;
	int nvalues;
	int max_values;
} gc_remap_hooks = {0};

HL_API void hl_gc_set_remap_hook( hl_type *t, void (*hook)( void *value ) ) {
	gc_global_lock(true);
	int i;
	for(i=0;i<gc_remap_hooks.count;i++)
		if( gc_remap_hooks.types[i] == t ) break;
	if( i == gc_remap_hooks.count ) {
		gc_remap_hooks.count++;
		gc_remap_hooks.types = (hl_type**)realloc(gc_remap_hooks.types, sizeof(hl_type*) * gc_remap_hooks.count);
		gc_remap_hooks.hooks = (void (**)( void * ))realloc(gc_remap_hooks.hooks, sizeof(void*) * gc_remap_hooks.count);
	}
	gc_remap_hooks.types[i] = t;
	gc_remap_hooks.hooks[i] = hook;
	gc_global_lock(false);
}

static void gc_find_hook_value( void *block, int size ) {
	if( size < (int)sizeof(void*) ) return;
	hl_type *t = *(hl_type**)block;
	for(int i=0;i<gc_remap_hooks.count;i++)
		if( gc_remap_hooks.types[i] == t ) {
			if( gc_remap_hooks.nvalues == gc_remap_hooks.max_values ) {
				gc_remap_hooks.max_values = gc_remap_hooks.max_values ? gc_remap_hooks.max_values * 2 : 64;
				gc_remap_hooks.values = (void**)realloc(gc_remap_hooks.values, sizeof(void*) * gc_remap_hooks.max_values);
				gc_remap_hooks.kinds = (int*)realloc(gc_remap_hooks.kinds, sizeof(int) * gc_remap_hooks.max_values);
			}
			gc_remap_hooks.values[gc_remap_hooks.nvalues] = block;
			gc_remap_hooks.kinds[gc_remap_hooks.nvalues] = i;
			gc_remap_hooks.nvalues++;
			return;
		}
}

static void gc_find_hook_page( gc_pheader *p, int private_data ) {
	if( p->page_kind == MEM_KIND_DYNAMIC || p->page_kind == MEM_KIND_RAW )
		gc_iter_live_blocks(p, gc_find_hook_value);
}

HL_API void hl_gc_remap_apply() {
	if( gc_remap.count == 0 ) return;
	gc_global_lock(true);
	gc_major();
	gc_remap_hooks.nvalues = 0;
	if( gc_remap_hooks.count ) gc_iter_pages(gc_find_hook_page);
	gc_global_lock(false);
	free(gc_remap.olds);
	free(gc_remap.news);
	memset(&gc_remap, 0, sizeof(gc_remap));
	int n = gc_remap_hooks.nvalues;
	void **values = (void**)malloc(sizeof(void*) * (n + 1));
	int *kinds = (int*)malloc(sizeof(int) * (n + 1));
	memcpy(values, gc_remap_hooks.values, sizeof(void*) * n);
	memcpy(kinds, gc_remap_hooks.kinds, sizeof(int) * n);
	for(int i=0;i<n;i++)
		gc_remap_hooks.hooks[kinds[i]](values[i]);
	free(values);
	free(kinds);
}

HL_API int hl_gc_get_live_objects( hl_type *t, varray *arr ) {
	if( !hl_is_dynamic(t) ) return -1;
	gc_global_lock(true);
	gc_stop_world(true);
	gc_mark();

	live_obj.t = t;
	live_obj.count = 0;
	live_obj.page_kinds = (1 << MEM_KIND_DYNAMIC) + (1 << MEM_KIND_NOPTR);
	if( t->kind == HOBJ ) {
		live_obj.page_kinds = hl_get_obj_rt(t)->hasPtr ? 1 << MEM_KIND_DYNAMIC : 1 << MEM_KIND_NOPTR;
	}
	live_obj.arr = arr;
	live_obj.index = 0;
	gc_iter_pages(gc_count_live_page);

	gc_stop_world(false);
	gc_global_lock(false);
	return live_obj.count;
}

#ifdef HL_VCC
#	pragma optimize( "", off )
#endif
HL_API vdynamic *hl_debug_call( int mode, vdynamic *v ) {
	return NULL;
}
#ifdef HL_VCC
#	pragma optimize( "", on )
#endif

DEFINE_PRIM(_VOID, gc_major, _NO_ARG);
DEFINE_PRIM(_VOID, gc_enable, _BOOL);
DEFINE_PRIM(_VOID, gc_profile, _BOOL);
DEFINE_PRIM(_VOID, gc_stats, _REF(_F64) _REF(_F64) _REF(_F64));
DEFINE_PRIM(_VOID, gc_dump_memory, _BYTES);
DEFINE_PRIM(_I32, gc_get_live_objects, _TYPE _ARR);
DEFINE_PRIM(_I32, gc_get_flags, _NO_ARG);
DEFINE_PRIM(_VOID, gc_set_flags, _I32);
DEFINE_PRIM(_DYN, debug_call, _I32 _DYN);
DEFINE_PRIM(_VOID, blocking, _BOOL);
DEFINE_PRIM(_VOID, gc_safepoint, _NO_ARG);
DEFINE_PRIM(_VOID, set_thread_flags, _I32 _I32);
