/*
 * Copyright (C)2015-2016 Haxe Foundation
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
#include <hlmodule.h>
#include <jit.h>
#include <setjmp.h>
#include "data_struct.h"

//#define EMIT_DEBUG

#ifdef EMIT_DEBUG
#	define emit_debug	jit_debug
#else
#	define emit_debug(...)
#endif

int hl_emit_mode_sizes[] = {0,1,2,4,HL_WSIZE,8,4,0,0};

#define SCOPE_NONE	-2

typedef struct {
	hl_type *t;
	int id;
	int write_pos;
	int scope_end;
} vreg;

#define MAX_TMP_ARGS	256
#define MAX_TRAPS		32

typedef struct _linked_inf linked_inf;
typedef struct _emit_block emit_block;
typedef struct _tmp_phi tmp_phi;

#define S_TYPE			blocks
#define S_NAME(name)	blocks_##name
#define S_VALUE			emit_block*
#include "data_struct.c"
#define blocks_add(set,v)		blocks_add_impl(DEF_ALLOC,&(set),v)

#define S_TYPE			phi_arr
#define S_NAME(name)	phi_##name
#define S_VALUE			tmp_phi*
#include "data_struct.c"
#define phi_add(set,v)		phi_add_impl(DEF_ALLOC,&(set),v)

#define S_SORTED

#define S_MAP
#define S_TYPE			ereg_map
#define S_NAME(name)	ereg_##name
#define S_KEY			ereg
#define S_VALUE			emit_block*
#include "data_struct.c"
#define ereg_add(set,k,v)		ereg_add_pair_impl(DEF_ALLOC,&(set),k,v)

#define S_MAP

#define S_TYPE			vreg_map
#define S_NAME(name)	vreg_##name
#define S_KEY			int
#define S_VALUE			ereg
#include "data_struct.c"
#define vreg_replace(set,k,v) vreg_replace_impl(DEF_ALLOC,&(set),k,v)

struct _linked_inf {
	int id;
	void *ptr;
	linked_inf *next;
};

struct _emit_block {
	int id;
	int start_pos;
	int end_pos;
	int wait_nexts;
	bool sealed;
	blocks nexts;
	blocks preds;
	vreg_map written_vars;
	phi_arr phis;
	emit_block *wait_seal_next;
};

struct _tmp_phi {
	ereg value;
	vreg *r;
	ereg target;
	int final_id;
	bool locked;
	bool opt;
	emit_mode mode;
	emit_block *b;
	ereg_map vals;
	phi_arr ref_phis;
	linked_inf *ref_blocks;
};

typedef struct {
	ereg stack;
	int target;
	int start;
	emit_block *block;
} trap_inf;

struct _emit_ctx {
	hl_module *mod;
	hl_function *fun;
	jit_ctx *jit;

	einstr *instrs;
	vreg *vregs;
	tmp_phi **phis;
	int max_instrs;
	int max_regs;
	int max_phis;
	int emit_pos;
	int op_pos;
	int phi_count;
	int phi_depth;
	bool flushed;

	ereg tmp_args[MAX_TMP_ARGS];
	trap_inf traps[MAX_TRAPS];
	int *pos_map;
	int pos_map_size;
	int trap_count;
	int trap_pops;

	int_arr args_data;
	int_arr jump_regs;
	int_arr values;
	int_arr null_checks;
	int_arr values_track;
	int_arr live_ends;
	int_arr debug_live;
	int current_assign;
	bool in_args;

	blocks blocks;
	emit_block *current_block;
	emit_block *wait_seal;
	linked_inf *arrival_points;
	vclosure *closure_list;
};

#define R(i)	(ctx->vregs + (i))

#define LOAD(r) emit_load_reg(ctx, r)
#define STORE(r, v) emit_store_reg(ctx, r, v)
#define LOAD_CONST(v, t) emit_load_const(ctx, (uint64)(v), t)
#define LOAD_CONST_PTR(v) LOAD_CONST(v,&hlt_bytes)
#define LOAD_MEM(v, offs, t) emit_load_mem(ctx, v, offs, t, t)
#define LOAD_MEM_PTR(v, offs) LOAD_MEM(v, offs, &hlt_bytes)
#define STORE_MEM(to, offs, v) emit_store_mem(ctx, to, offs, v)
#define LOAD_OBJ_METHOD(obj,id) LOAD_MEM_PTR(LOAD_MEM_PTR(obj,0),sizeof(hl_type)+HL_WSIZE*(id))
#define OFFSET(base,index,mult,offset) emit_gen_ext(ctx, LEA, base, index, M_PTR, (mult) | ((offset) << 8))
#define BREAK() emit_gen(ctx, DEBUG_BREAK, UNUSED, UNUSED, 0)
#define GET_MODE(r) emit_get_mode(ctx,r)
#define GET_PHI(r) ctx->phis[-(r)-1]
#define HDYN_VALUE 8

static hl_type hlt_ui8 = { HUI8, 0 };
static hl_type hlt_ui16 = { HUI16, 0 };

static vdynamic jit_dyn_bool_values[2];
vdynamic * const hl_emit_dyn_bools[2] = { &jit_dyn_bool_values[0], &jit_dyn_bool_values[1] };

static linked_inf *link_add( emit_ctx *ctx, int id, void *ptr, linked_inf *head ) {
	linked_inf *l = hl_malloc(&ctx->jit->falloc,sizeof(linked_inf));
	l->id = id;
	l->ptr = ptr;
	l->next = head;
	return l;
}

static linked_inf *link_add_sort_unique( emit_ctx *ctx, int id, void *ptr, linked_inf *head ) {
	linked_inf *prev = NULL;
	linked_inf *cur = head;
	while( cur && cur->id < id ) {
		prev = cur;
		cur = cur->next;
	}
	// check duplicate
	while( cur && cur->id == id ) {
		if( cur->ptr == ptr )
			return head;
		cur = cur->next;
	}
	// insert
	linked_inf *l = hl_malloc(&ctx->jit->falloc,sizeof(linked_inf));
	l->id = id;
	l->ptr = ptr;
	if( !prev ) {
		l->next = head;
		return l;
	} else {
		l->next = prev->next;
		prev->next = l;
		return head;
	}
}

static linked_inf *link_add_sort_replace( emit_ctx *ctx, int id, void *ptr, linked_inf *head ) {
	linked_inf *prev = NULL;
	linked_inf *cur = head;
	while( cur && cur->id < id ) {
		prev = cur;
		cur = cur->next;
	}
	// replace duplicate
	if( cur && cur->id == id ) {
		cur->ptr = ptr;
		return head;
	}
	// insert
	linked_inf *l = hl_malloc(&ctx->jit->falloc,sizeof(linked_inf));
	l->id = id;
	l->ptr = ptr;
	if( !prev ) {
		l->next = head;
		return l;
	} else {
		l->next = prev->next;
		prev->next = l;
		return head;
	}
}

static void *link_sort_lookup( linked_inf *head, int id ) {
	while( head && head->id < id )
		head = head->next;
	if( head && head->id == id )
		return head->ptr;
	return NULL;
}

static linked_inf *link_sort_remove( linked_inf *head, int id ) {
	linked_inf *prev = NULL;
	linked_inf *cur = head;
	while( cur && cur->id < id ) {
		prev = cur;
		cur = cur->next;
	}
	if( cur && cur->id == id ) {
		if( !prev )
			return cur->next;
		prev->next = cur->next;
		return head;
	}
	return head;
}

static emit_mode hl_type_mode( hl_type *t ) {
	static emit_mode CONV[] = {
		M_VOID,
		M_UI8,
		M_UI16,
		M_I32,
		M_PTR,
		M_F32,
		M_F64,
		sizeof(bool) == 1 ? M_UI8 : M_I32,
	};
	if( t->kind <= HBOOL )
		return CONV[t->kind];
	return M_PTR;
}

static ereg new_value( emit_ctx *ctx ) {
	ereg r = int_arr_count(ctx->values);
	int_arr_add(ctx->values, ctx->emit_pos-1);
	return r;
}

static ereg *get_tmp_args( emit_ctx *ctx, int count ) {
	if( count > MAX_TMP_ARGS ) jit_error("Too many arguments");
	return ctx->tmp_args;
}

static emit_mode emit_get_mode( emit_ctx *ctx, ereg v ) {
	if( IS_NULL(v) ) jit_assert();
	if( v < 0 )
		return GET_PHI(v)->mode;
	return ctx->instrs[int_arr_get(ctx->values,v)].mode;
}

static bool emit_get_const( emit_ctx *ctx, ereg v, uint64 *out ) {
	einstr *e;
	if( IS_NULL(v) || v < 0 )
		return false; // phis are not resolved here
	if( REG_KIND(v) == R_CONST ) {
		*out = (uint64)(int64)REG_VALUE(v);
		return true;
	}
	if( REG_KIND(v) != R_VALUE )
		return false;
	e = ctx->instrs + int_arr_get(ctx->values,v);
	if( e->op != LOAD_CONST )
		return false;
	*out = e->value;
	return true;
}

static const char *phi_prefix( emit_ctx *ctx ) {
	static char tmp[20];
	int sp = 3 + ctx->phi_depth * 2;
	if( sp > 19 ) sp = 19;
	memset(tmp,0x20,sp);
	tmp[sp] = 0;
	return tmp;
}

static einstr *emit_instr( emit_ctx *ctx, emit_op op ) {
	if( ctx->emit_pos == ctx->max_instrs ) {
		int pos = ctx->emit_pos;
		int next_size = ctx->max_instrs ? (ctx->max_instrs << 1) : 256;
		einstr *instrs = (einstr*)malloc(sizeof(einstr) * next_size);
		if( instrs == NULL ) jit_error("Out of memory");
		memcpy(instrs, ctx->instrs, pos * sizeof(einstr));
		memset(instrs + pos, 0, (next_size - pos) * sizeof(einstr));
		free(ctx->instrs);
		ctx->instrs = instrs;
		ctx->max_instrs = next_size;
	} else if( (ctx->emit_pos & 0xFF) == 0 )
		memset(ctx->instrs + ctx->emit_pos, 0, 256 * sizeof(einstr));
	einstr *e = ctx->instrs + ctx->emit_pos++;
	e->op = op;
	return e;
}

static void emit_store_mem( emit_ctx *ctx, ereg to, int offs, ereg from ) {
	einstr *e = emit_instr(ctx, STORE);
	e->mode = GET_MODE(from);
	e->size_offs = offs;
	e->a = to;
	e->b = from;
}

#define store_args hl_emit_store_args
void hl_emit_store_args( emit_ctx *ctx, einstr *e, ereg *args, int count ) {
	if( count < 0 ) jit_assert();
	if( count > MAX_TMP_ARGS ) jit_error("Too many arguments");
	e->nargs = (unsigned short)count;
	if( count == 0 ) return;
	if( count == 1 ) {
		e->size_offs = args[0];
		return;
	}
	int *args_data = int_arr_reserve(ctx->args_data, count);
	e->size_offs = (int)(args_data - ctx->args_data.values);
	memcpy(args_data, args, sizeof(int) * count);
}

ereg *hl_emit_get_args( emit_ctx *ctx, einstr *e ) {
	if( e->nargs == 0 )
		return NULL;
	if( e->nargs == 1 )
		return (ereg*)&e->size_offs;
	return (ereg*)(ctx->args_data.values + e->size_offs);
}

static ereg emit_gen_ext( emit_ctx *ctx, emit_op op, ereg a, ereg b, int mode, int size_offs ) {
	einstr *e = emit_instr(ctx, op);
	if( (unsigned char)mode != mode ) jit_assert();
	e->mode = (unsigned char)mode;
	e->size_offs = size_offs;
	e->a = a;
	e->b = b;
	return mode == 0 || mode == M_NORET ? UNUSED : new_value(ctx);
}

static ereg emit_gen( emit_ctx *ctx, emit_op op, ereg a, ereg b, int mode ) {
	return emit_gen_ext(ctx,op,a,b,mode,0);
}

static ereg emit_gen_size( emit_ctx *ctx, emit_op op, int size_offs ) {
	return emit_gen_ext(ctx,op,UNUSED,UNUSED,op==ALLOC_STACK ? M_PTR : 0,size_offs);
}

static void patch_instr_mode( emit_ctx *ctx, int mode ) {
	ctx->instrs[ctx->emit_pos-1].mode = (unsigned char)mode;
}

static tmp_phi *alloc_phi( emit_ctx *ctx, emit_block *b, vreg *r ) {
	if( ctx->phi_count == ctx->max_phis ) {
		int new_size = ctx->max_phis ? ctx->max_phis << 1 : 64;
		tmp_phi **phis = (tmp_phi**)malloc(sizeof(tmp_phi*) * new_size);
		if( phis == NULL ) jit_error("Out of memory");
		memcpy(phis, ctx->phis, sizeof(tmp_phi*) * ctx->phi_count);
		free(ctx->phis);
		ctx->phis = phis;
		ctx->max_phis = new_size;
	}
	tmp_phi *p = (tmp_phi*)hl_zalloc(&ctx->jit->falloc, sizeof(tmp_phi));
	p->b = b;
	p->r = r;
	if( r ) p->mode = hl_type_mode(r->t);
	p->value = -(++ctx->phi_count);
	phi_add(b->phis,p);
	GET_PHI(p->value) = p;
	return p;
}

static emit_block *alloc_block( emit_ctx *ctx ) {
	emit_block *b = hl_zalloc(&ctx->jit->falloc, sizeof(emit_block));
	b->id = blocks_count(ctx->blocks);
	b->start_pos = ctx->emit_pos;
	blocks_add(ctx->blocks, b);
	if( b->id > 0 ) emit_gen_size(ctx, BLOCK, b->id);
	return b;
}

static void block_add_pred( emit_ctx *ctx, emit_block *b, emit_block *p ) {
	for_iter(blocks,p2,b->preds)
		if( p2 == p )
			return;
	blocks_add(b->preds,p);
	blocks_add(p->nexts,b);
	emit_debug("  PRED #%d\n",p->id);
}

static void store_block_var( emit_ctx *ctx, emit_block *b, vreg *r, ereg v ) {
	if( IS_NULL(v) ) jit_assert();
	if( vreg_replace(b->written_vars,r->id,v) && v < 0 ) {
		tmp_phi *p = GET_PHI(v);
		p->ref_blocks = link_add(ctx,b->id,b,p->ref_blocks);
	}
}

static bool split_block( emit_ctx *ctx ) {
	if( ctx->current_block->start_pos == ctx->emit_pos-1 )
		return false;
	emit_block *b = alloc_block(ctx);
	b->sealed = true;
	emit_debug("BLOCK #%d@%X[%X]\n",b->id,b->start_pos,ctx->op_pos);
	while( ctx->arrival_points && ctx->arrival_points->id == ctx->op_pos ) {
		block_add_pred(ctx, b, (emit_block*)ctx->arrival_points->ptr);
		ctx->arrival_points = ctx->arrival_points->next;
	}
	einstr *eprev = &ctx->instrs[b->start_pos-1];
	if( eprev->op == JCOND || (eprev->op != JUMP && eprev->op != JUMP_TABLE && eprev->op != RET && eprev->mode != M_NORET) )
		block_add_pred(ctx, b, ctx->current_block);
	ctx->current_block->end_pos = b->start_pos;
	ctx->current_block = b;
	return true;
}

static void add_jump_target( emit_ctx *ctx, int offs ) {
	if( offs == 0 && ctx->current_block->start_pos == ctx->emit_pos-1 )
		return;
	int target = offs + ctx->op_pos + 1;
	ctx->arrival_points = link_add_sort_unique(ctx, target, ctx->current_block, ctx->arrival_points);
}

static int emit_jump( emit_ctx *ctx, bool cond ) {
	int p = ctx->emit_pos;
	emit_gen(ctx, cond ? JCOND : JUMP, UNUSED, UNUSED, 0);
	if( !cond ) add_jump_target(ctx, 0);
	split_block(ctx);
	return p;
}

static emit_block *find_block_at( emit_ctx *ctx, int pos ) {
	int min = 0;
	int max = blocks_count(ctx->blocks);
	while( min < max ) {
		int mid = (min + max) >> 1;
		if( blocks_get(ctx->blocks,mid)->start_pos <= pos ) min = mid + 1; else max = mid;
	}
	return min == 0 ? NULL : blocks_get(ctx->blocks,min-1);
}

static void patch_jump( emit_ctx *ctx, int jpos ) {
	// find the block our initial jump was
	emit_block *b = find_block_at(ctx, jpos);
	if( !b || b == ctx->current_block ) jit_assert();
	// patch opcode
	bool after_block = ctx->current_block->start_pos == ctx->emit_pos-1;
	ctx->instrs[jpos].size_offs = ctx->emit_pos - (after_block?1:0) - (jpos + 1);
	if( after_block ) {
		block_add_pred(ctx, ctx->current_block, b);
	} else {
		if( !split_block(ctx) ) jit_assert();
	}
}

static void register_jump( emit_ctx *ctx, int jpos, int offs ) {
	int target = offs + ctx->op_pos + 1;
	int_arr_add(ctx->jump_regs, jpos);
	int_arr_add(ctx->jump_regs, target);
	if( offs > 0 ) add_jump_target(ctx, offs);
}

static ereg emit_load_const( emit_ctx *ctx, uint64 value, hl_type *size_t ) {
	einstr *e = emit_instr(ctx, LOAD_CONST);
	e->mode = hl_type_mode(size_t);
	e->value = value;
	return new_value(ctx);
}

static ereg emit_load_mem( emit_ctx *ctx, ereg v, int offset, hl_type *size_t, hl_type *to_t ) {
	einstr *e = emit_instr(ctx, LOAD_ADDR);
	e->mode = hl_type_mode(to_t);
	e->a = v;
	e->nargs = hl_type_mode(size_t);
	e->size_offs = offset;
	return new_value(ctx);
}

static ereg emit_load_reg_block( emit_ctx *ctx, emit_block *b, vreg *r );

static void emit_store_reg( emit_ctx *ctx, vreg *to, ereg v ) {
	if( to->t->kind == HVOID ) return;
	if( IS_NULL(v) ) jit_assert();
	store_block_var(ctx,ctx->current_block,to,v);
	if( ctx->trap_count > 0 ) {
		ereg prev = UNUSED;
		for(int i=0;i<ctx->trap_count;i++) {
			trap_inf *t = &ctx->traps[i];
			if( to->write_pos < 0 || to->write_pos > t->start ) continue;
			ereg tv = emit_load_reg_block(ctx, t->block, to);
			if( tv == prev ) continue;
			STORE_MEM(emit_gen(ctx,ADDRESS,tv,UNUSED,M_PTR), 0, v);
			prev = tv;
		}
	} else {
		// arguments are tracked by index by the caller, they have no op position
		if( !ctx->in_args && ctx->current_assign < ctx->fun->nassigns && ASSIGN_POS(ctx->fun,ctx->current_assign) == ctx->op_pos ) {
			int_arr_add(ctx->values_track,ctx->current_assign);
			int_arr_add(ctx->values_track,v);
			if( ctx->mod->debug ) {
				int scope_end = ASSIGN_SCOPE_END(ctx->fun,ctx->current_assign);
				int_arr_add(ctx->live_ends,v);
				int_arr_add(ctx->live_ends,scope_end);
				if( scope_end >= 0 ) {
					if( to->scope_end == SCOPE_NONE )
						int_arr_add(ctx->debug_live,to->id);
					to->scope_end = scope_end;
				}
			}
			ctx->current_assign++;
		}
	}
	if( to->write_pos < 0 ) to->write_pos = ctx->emit_pos;
}

static ereg emit_native_call( emit_ctx *ctx, void *native_ptr, ereg args[], int nargs, hl_type *ret ) {
	einstr *e = emit_instr(ctx, CALL_PTR);
	e->mode = (unsigned char)(ret ? hl_type_mode(ret) : M_NORET);
	e->value = (int_val)native_ptr;
	store_args(ctx, e, args, nargs);
	return ret == NULL || e->mode == M_VOID ? UNUSED : new_value(ctx);
}

static ereg emit_dyn_call( emit_ctx *ctx, ereg f, ereg args[], int nargs, hl_type *ret ) {
	einstr *e = emit_instr(ctx, CALL_REG);
	e->mode = hl_type_mode(ret);
	e->a = f;
	store_args(ctx, e, args, nargs);
	return e->mode == M_VOID ? UNUSED : new_value(ctx);
}

static void emit_test( emit_ctx *ctx, ereg v, hl_op o ) {
	emit_gen_ext(ctx, TEST, v, UNUSED, 0, o);
	patch_instr_mode(ctx, GET_MODE(v));
}

static void emit_cmp( emit_ctx *ctx, ereg a, ereg b, hl_op o ) {
	emit_gen_ext(ctx, CMP, a, b, 0, o);
	patch_instr_mode(ctx, GET_MODE(a));
}

static void phi_remove_val( emit_ctx *ctx, tmp_phi *p, ereg v ) {
	ereg_remove(&p->vals,v);
	emit_debug("%sPHI-REM-DEP %s = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), val_str(v,p->mode));
}

static void phi_add_val( emit_ctx *ctx, tmp_phi *p, ereg v, emit_block *from ) {
	if( !p->b ) jit_assert();
	if( IS_NULL(v) ) jit_assert();
	if( p->value == v )
		return;
	if( !ereg_add(p->vals,v,from) )
		return;
	emit_debug("%sPHI-DEP %s:#%d = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), from->id, val_str(v,p->mode));
	if( v < 0 ) {
		tmp_phi *p2 = GET_PHI(v);
		phi_add(p2->ref_phis,p);
	}
}

static ereg optimize_phi_rec( emit_ctx *ctx, tmp_phi *p ) {

	if( p->locked ) jit_assert();
	ereg same = UNUSED;
	for_iter_key(ereg,v,p->vals) {
		if( v == same || v == p->value )
			continue;
		if( !IS_NULL(same) )
			return p->value;
		same = v;
	}
	if( IS_NULL(same) )
		return p->value; // sealed (no dep yet)

	if( !phi_count(p->ref_phis) && !p->ref_blocks )
		return same;

	if( p->locked || p->opt ) jit_assert();

	emit_debug("%sPHI-OPT %s = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), val_str(same,p->mode));
	p->opt = true;
	ctx->phi_depth++;
	linked_inf *l = p->ref_blocks;
	while( l ) {
		emit_block *b = (emit_block*)l->ptr;
		if( vreg_find(b->written_vars,p->r->id) == p->value )
			store_block_var(ctx,b,p->r,same);
		l = l->next;
	}
	for_iter(phi,p2,p->ref_phis) {
		emit_block *bsame = ereg_find(p2->vals,p->value);
		phi_remove_val(ctx,p2,p->value);
		phi_add_val(ctx,p2,same,bsame);
	}
	p->ref_blocks = NULL;
	int count = phi_count(p->ref_phis);
	tmp_phi **phis = phi_free(&p->ref_phis);
	for(int i=0;i<count;i++)
		optimize_phi_rec(ctx, phis[i]);
	ctx->phi_depth--;
	emit_debug("%sPHI-OPT-DONE %s = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), val_str(same,p->mode));
	return optimize_phi_rec(ctx,p);
}

static ereg emit_load_reg_block( emit_ctx *ctx, emit_block *b, vreg *r );

static ereg gather_phis( emit_ctx *ctx, tmp_phi *p ) {
	p->locked = true;
	for_iter(blocks,b,p->b->preds) {
		ereg r = p->r ? emit_load_reg_block(ctx, b, p->r) : p->value;
		phi_add_val(ctx, p, r, b);
	}
	p->locked = false;
	return optimize_phi_rec(ctx, p);
}

static ereg emit_load_reg_block( emit_ctx *ctx, emit_block *b, vreg *r ) {
	ereg v = vreg_find(b->written_vars,r->id);
	if( !IS_NULL(v) )
		return v;
	if( !b->sealed ) {
		tmp_phi *p = alloc_phi(ctx,b,r);
		emit_debug("%sPHI-SEALED %s = R%d\n",phi_prefix(ctx),val_str(p->value,p->mode),r->id);
		v = p->value;
	} else if( blocks_count(b->preds) == 1 )
		v = emit_load_reg_block(ctx, blocks_get(b->preds,0), r);
	else {
		tmp_phi *p = alloc_phi(ctx,b,r);
		store_block_var(ctx,b,r,p->value);
		v = gather_phis(ctx, p);
	}
	store_block_var(ctx,b,r,v);
	return v;
}

static ereg emit_load_reg( emit_ctx *ctx, vreg *r ) {
	return emit_load_reg_block(ctx, ctx->current_block, r);
}

static void emit_debug_scope_phis( emit_ctx *ctx ) {
	int count = int_arr_count(ctx->debug_live);
	int nops = ctx->fun->nops;
	int w = 0;
	for(int i=0;i<count;i++) {
		int id = int_arr_get(ctx->debug_live,i);
		vreg *r = R(id);
		int scope_end = r->scope_end;
		if( scope_end >= 0 && scope_end < nops && scope_end <= ctx->op_pos ) {
			r->scope_end = SCOPE_NONE;
			continue;
		}
		*int_arr_addr(ctx->debug_live,w++) = id;
		emit_load_reg_block(ctx, ctx->current_block, r);
	}
	ctx->debug_live.cur = w;
}

static void seal_block( emit_ctx *ctx, emit_block *b ) {
	emit_debug("  SEAL #%d\n",b->id);
	for_iter(phi,p,b->phis)
		gather_phis(ctx, p);
	b->sealed = true;
}

static ereg emit_call_fid( emit_ctx *ctx, int findex, ereg *args, int nargs, emit_mode mode ) {
	einstr *e = emit_instr(ctx, CALL_FUN);
	e->mode = mode;
	e->a = findex;
	store_args(ctx, e, args, nargs);
	return mode == M_VOID ? UNUSED : new_value(ctx);
}

static void *fun_extern( hl_module *m, int findex ) {
	return m->functions_extern ? m->functions_extern[findex] : NULL;
}

static ereg emit_compare_call( emit_ctx *ctx, hl_type *t, ereg args[] ) {
	hl_runtime_obj *rt = hl_get_obj_rt(t);
	if( t->obj->m != &ctx->mod->ctx )
		return emit_dyn_call(ctx, LOAD_CONST_PTR(rt->compareFun), args, 2, &hlt_i32);
	return emit_call_fid(ctx, (int)(int_val)rt->compareFun, args, 2, M_I32);
}

static void emit_call_fun( emit_ctx *ctx, vreg *dst, int findex, int count, int *args_regs ) {
	hl_module *m = ctx->mod;
	int fid = m->functions_indexes[findex];
	bool isNative = fid >= m->code->nfunctions;
	ereg *args = get_tmp_args(ctx, count);
	for(int i=0;i<count;i++)
		args[i] = LOAD(R(args_regs[i]));
	if( isNative ) {
		hl_native *n = m->code->natives + (fid - m->code->nfunctions);
		int fm = -1;
		if( count == 1 && R(args_regs[0])->t->kind == HF64 && strcmp(n->lib,"std") == 0 ) {
			hl_type_kind rk = HVOID;
			if( strcmp(n->name,"math_sqrt") == 0 ) { fm = FM_SQRT; rk = HF64; }
			else if( strcmp(n->name,"math_abs") == 0 ) { fm = FM_ABS; rk = HF64; }
			else if( strcmp(n->name,"math_isnan") == 0 ) { fm = FM_ISNAN; rk = HBOOL; }
			else if( strcmp(n->name,"math_floor") == 0 ) { fm = FM_FLOOR; rk = HI32; }
			else if( strcmp(n->name,"math_ceil") == 0 ) { fm = FM_CEIL; rk = HI32; }
			if( fm >= 0 && (dst->t->kind != rk || !(ctx->jit->cfg.fmath_ops & (1 << fm))) )
				fm = -1;
		}
		if( fm >= 0 )
			STORE(dst, emit_gen_ext(ctx, FMATH, args[0], UNUSED, hl_type_mode(dst->t), fm));
		else
			STORE(dst, emit_native_call(ctx, m->functions_ptrs[findex], args, count, dst->t));
	} else if( fun_extern(m, findex) ) {
		ereg out = emit_dyn_call(ctx, LOAD_CONST_PTR(fun_extern(m, findex)), args, count, dst->t);
		if( out ) STORE(dst, out);
	} else {
		ereg out = emit_call_fid(ctx,findex,args,count,hl_type_mode(dst->t));
		if( out ) STORE(dst, out);
	}
}

static vclosure *alloc_static_closure( emit_ctx *ctx, int fid ) {
	hl_module *m = ctx->mod;
	vclosure *c = hl_malloc(&m->ctx.alloc,sizeof(vclosure));
	int fidx = m->functions_indexes[fid];
	c->hasValue = 0;
	if( fidx >= m->code->nfunctions ) {
		// native
		c->t = m->code->natives[fidx - m->code->nfunctions].t;
		c->fun = m->functions_ptrs[fid];
		c->value = NULL;
	} else if( fun_extern(m, fid) ) {
		c->t = m->code->functions[fidx].type;
		c->fun = fun_extern(m, fid);
		c->value = NULL;
	} else {
		c->t = m->code->functions[fidx].type;
		c->fun = (void*)(int_val)fid;
		c->value = ctx->closure_list;
		ctx->closure_list = c;
	}
	return c;
}

static void *get_dynget( hl_type *t ) {
	switch( t->kind ) {
	case HF32:
		return hl_dyn_getf;
	case HF64:
		return hl_dyn_getd;
	case HI64:
	case HGUID:
		return hl_dyn_geti64;
	case HI32:
	case HUI16:
	case HUI8:
	case HBOOL:
		return hl_dyn_geti;
	default:
		return hl_dyn_getp;
	}
}

static void *get_dynset( hl_type *t ) {
	switch( t->kind ) {
	case HF32:
		return hl_dyn_setf;
	case HF64:
		return hl_dyn_setd;
	case HI64:
	case HGUID:
		return hl_dyn_seti64;
	case HI32:
	case HUI16:
	case HUI8:
	case HBOOL:
		return hl_dyn_seti;
	default:
		return hl_dyn_setp;
	}
}

static void *get_dyncast( hl_type *t ) {
	switch( t->kind ) {
	case HF32:
		return hl_dyn_castf;
	case HF64:
		return hl_dyn_castd;
	case HI64:
	case HGUID:
		return hl_dyn_casti64;
	case HI32:
	case HUI16:
	case HUI8:
	case HBOOL:
		return hl_dyn_casti;
	default:
		return hl_dyn_castp;
	}
}

static void emit_store_size( emit_ctx *ctx, ereg dst, int dst_offset, ereg src, int src_offset, int total_size ) {
	int offset = 0;
	while( offset < total_size) {
		int remain = total_size - offset;
		hl_type *ct = remain >= HL_WSIZE ? &hlt_bytes : (remain >= 4 ? &hlt_i32 : &hlt_ui8);
		STORE_MEM(dst, dst_offset+offset, LOAD_MEM(src,src_offset+offset,ct));
		offset += hl_type_size(ct);
	}
}


// overwrite a pointer in the heap, see hl_gc_barrier
static void emit_store_heap( emit_ctx *ctx, ereg to, int offs, ereg v, hl_type *t ) {
	if( hl_is_ptr(t) )
		emit_gen_ext(ctx, WBARRIER, to, UNUSED, M_NONE, offs);
	STORE_MEM(to, offs, v);
}

// overwrite a struct stored in the heap
static void emit_store_heap_struct( emit_ctx *ctx, ereg to, int offs, ereg from, hl_type *t ) {
	int size = hl_get_obj_rt(t)->size;
	if( t->mark_bits ) {
		for(int i=0;i<size/HL_WSIZE;i++)
			if( t->mark_bits[i>>5] & (1U << (i&31)) )
				emit_gen_ext(ctx, WBARRIER, to, UNUSED, M_NONE, offs + i * HL_WSIZE);
	}
	emit_store_size(ctx, to, offs, from, 0, size);
}

static ereg emit_conv( emit_ctx *ctx, ereg v, emit_mode from, emit_mode to, bool _unsigned ) {
	if( from == to && !_unsigned )
		return emit_gen(ctx,MOV,v,UNUSED,to);
	if( IS_FLOAT(from) != IS_FLOAT(to) )
		return emit_gen_ext(ctx, _unsigned ? CONV_UNSIGNED : CONV, v, UNUSED, to, from);
	return emit_gen_ext(ctx, CONV, v, UNUSED, to, from);
}

static bool dyn_need_type( hl_type *t ) {
	return !(t->kind == HF32 || t->kind == HF64 || t->kind == HI64 || t->kind == HGUID);
}

static void emit_dyn_cast( emit_ctx *ctx, ereg v, hl_type *t, vreg *dst ) {
	hl_type *dt = dst->t;
	if( t->kind == HNULL && t->tparam->kind == dt->kind ) {
		emit_test(ctx, v, OJNotNull);
		int jnot = emit_jump(ctx, true);
		ereg v1 = LOAD_CONST(0,dt);
		STORE(dst, v1);
		int jend = emit_jump(ctx, false);
		patch_jump(ctx, jnot);
		ereg v2 = LOAD_MEM(v,HDYN_VALUE,dt);
		STORE(dst, v2);
		patch_jump(ctx, jend);
		return;
	}
	bool need_dyn = dyn_need_type(dt);
	int jend = -1, jnull = -1, jtype = -1;
	if( get_dyncast(dt) == (void*)hl_dyn_castp && hl_is_ptr(dt) && dt->kind != HNULL && dt->kind != HDYN && hl_is_dynamic(t) ) {
		emit_test(ctx, v, OJNull);
		jnull = emit_jump(ctx, true);
		emit_cmp(ctx, LOAD_MEM_PTR(v,0), LOAD_CONST_PTR(dt), OJNotEq);
		jtype = emit_jump(ctx, true);
		bool unbox = (t->kind == HDYN || t->kind == HNULL) && !hl_is_dynamic(dt);
		STORE(dst, unbox ? LOAD_MEM_PTR(v,HDYN_VALUE) : emit_gen(ctx,MOV,v,UNUSED,M_PTR));
		jend = emit_jump(ctx, false);
		patch_jump(ctx, jnull);
		patch_jump(ctx, jtype);
	}
	ereg st = emit_gen_size(ctx, ALLOC_STACK, HL_WSIZE);
	STORE_MEM(st, 0, v);
	ereg args[3];
	args[0] = st;
	args[1] = LOAD_CONST_PTR(t);
	if( need_dyn ) args[2] = LOAD_CONST_PTR(dt);
	ereg r = emit_native_call(ctx, get_dyncast(dt), args, need_dyn ? 3 : 2, dt);
	STORE(dst, r);
	if( jend >= 0 ) patch_jump(ctx, jend);
}

static void emit_opcode( emit_ctx *ctx, hl_opcode *o );

#define MAX_INLINE_ZERO	128

static void emit_stack_zero( emit_ctx *ctx, ereg st, int start, int size ) {
	if( size - start > MAX_INLINE_ZERO ) {
		ereg args[3];
		args[0] = st;
		args[1] = LOAD_CONST(0,&hlt_i32);
		args[2] = LOAD_CONST(size,&hlt_i64);
		emit_native_call(ctx,memset,args,3,&hlt_bytes);
	} else if( start < size ) {
		ereg zero = LOAD_CONST_PTR(NULL);
		for(int i=start;i<size;i+=HL_WSIZE)
			STORE_MEM(st,i,zero);
	}
}

static ereg emit_load_fun( emit_ctx *ctx, int findex ) {
	hl_module *m = ctx->mod;
	if( fun_extern(m, findex) )
		return LOAD_CONST_PTR(fun_extern(m, findex));
	einstr *e = emit_instr(ctx, LOAD_FUN);
	e->mode = M_PTR;
	e->size_offs = findex;
	return new_value(ctx);
}

/*
	Allocates in the stack frame of the function the value of the dst type : the compiler ensures that it is not
	used after the function returns, nor when the opcode is run again.
	The stack is scanned by the GC so it can point to GC values.
	Hot reload doesn't patch it: it is refused if a running function uses a type whose layout changes.
*/
static void emit_stack_alloc( emit_ctx *ctx, hl_opcode *o ) {
	hl_module *m = ctx->mod;
	vreg *dst = R(o->p1);
	hl_type *t = dst->t;
	ereg st;
#	define ALLOC(size) st = emit_gen_size(ctx, ALLOC_STACK, (size) + jit_pad_size(size,HL_WSIZE))
	switch( t->kind ) {
	case HOBJ:
	case HSTRUCT:
		{
			hl_runtime_obj *rt = hl_get_obj_rt(t);
			if( !rt->methods ) {
				// done by the first hl_alloc_obj
				emit_test(ctx, LOAD_MEM_PTR(LOAD_CONST_PTR(&rt->methods),0), OJNotNull);
				int jinit = emit_jump(ctx, true);
				ereg arg = LOAD_CONST_PTR(t);
				emit_native_call(ctx,hl_get_obj_proto,&arg,1,&hlt_bytes);
				patch_jump(ctx, jinit);
			}
			ALLOC(rt->size);
			emit_stack_zero(ctx, st, t->kind == HOBJ ? HL_WSIZE : 0, rt->size);
			if( t->kind == HOBJ ) STORE_MEM(st, 0, LOAD_CONST_PTR(t));
		}
		break;
	case HVIRTUAL:
		{
			int nfields = t->virt->nfields;
			int data = sizeof(vvirtual) + nfields * HL_WSIZE;
			ALLOC(data + t->virt->dataSize);
			emit_stack_zero(ctx, st, HL_WSIZE, data + t->virt->dataSize);
			STORE_MEM(st, 0, LOAD_CONST_PTR(t));
			for(int i=0;i<nfields;i++)
				STORE_MEM(st, sizeof(vvirtual) + i * HL_WSIZE, OFFSET(st,UNUSED,0,t->virt->indexes[i]));
		}
		break;
	case HENUM:
		{
			hl_enum_construct *c = &t->tenum->constructs[o->p2];
			ALLOC(c->size);
			if( !o->p3 ) emit_stack_zero(ctx, st, HL_WSIZE, c->size);
			STORE_MEM(st, 0, LOAD_CONST_PTR(t));
			STORE_MEM(st, HL_WSIZE, LOAD_CONST(o->p2,&hlt_i32));
			for(int i=0;i<o->p3;i++)
				STORE_MEM(st, c->offsets[i], LOAD(R(o->extra[i])));
		}
		break;
	case HFUN:
		ALLOC(sizeof(vclosure));
		STORE_MEM(st, 0, LOAD_CONST_PTR(hl_get_closure_type(m->code->functions[m->functions_indexes[o->p2]].type)));
		STORE_MEM(st, HL_WSIZE, emit_load_fun(ctx, o->p2));
		STORE_MEM(st, HL_WSIZE*2, LOAD_CONST(1,&hlt_i64)); // hasValue + stackCount
		STORE_MEM(st, HL_WSIZE*3, LOAD(R(o->extra[0])));
		break;
	case HDYN:
	case HNULL:
		{
			vreg *r = R(o->extra[0]);
			ALLOC(sizeof(vdynamic));
			STORE_MEM(st, 0, LOAD_CONST_PTR(r->t));
			STORE_MEM(st, HDYN_VALUE, LOAD_CONST_PTR(NULL));
			STORE_MEM(st, HDYN_VALUE, LOAD(r));
		}
		break;
	default:
		jit_assert();
	}
#	undef ALLOC
	STORE(dst, OFFSET(st,UNUSED,0,0));
}

static void remap_phi_reg( emit_ctx *ctx, ereg *r ) {
	if( *r >= 0 || IS_NULL(*r) )
		return;
	tmp_phi *p = GET_PHI(*r);
	while( p->final_id < 0 ) {
		if( p->target >= 0 ) {
			*r = p->target;
			return;
		}
		p = GET_PHI(p->target);
	}
	if( p->final_id == 0 )
		return;
	*r = -p->final_id; // new phis
}

static void emit_write_block( emit_ctx *ctx, emit_block *b ) {
	jit_ctx *jit = ctx->jit;
	eblock *bl = jit->blocks + b->id;
	bl->start_pos = b->id == 0 ? 0 : b->start_pos;
	bl->end_pos = b->end_pos;
	bl->pred_count = blocks_count(b->preds);
	bl->next_count = blocks_count(b->nexts);
	bl->preds = (int*)hl_malloc(&jit->falloc,sizeof(int)*bl->pred_count);
	bl->nexts = (int*)hl_malloc(&jit->falloc,sizeof(int)*bl->next_count);
	for(int i=0;i<bl->pred_count;i++)
		bl->preds[i] = blocks_get(b->preds,i)->id;
	for(int i=0;i<bl->next_count;i++)
		bl->nexts[i] = blocks_get(b->nexts,i)->id;
	// write phis
	{
		for_iter(phi,p,b->phis)
			if( p->final_id >= 0 )
				bl->phi_count++;
	}
	bl->phis = (ephi*)hl_zalloc(&jit->falloc,sizeof(ephi)*bl->phi_count);
	jit->phi_count += bl->phi_count;
	int i = 0;
	for_iter(phi,p,b->phis) {
		if( p->final_id < 0 )
			continue;
		ephi *p2 = bl->phis + i++;
		if( p->final_id == 0 )
			p2->value = p->value;
		else
			p2->value = -p->final_id;
		p2->mode = p->mode;
		p2->nvalues = ereg_count(p->vals);
		p2->values = (ereg*)hl_malloc(&jit->falloc,sizeof(ereg)*p2->nvalues);
		p2->blocks = (ereg*)hl_malloc(&jit->falloc,sizeof(int)*p2->nvalues);
		int k = 0;
		for_iter_key(ereg,v,p->vals) {
			remap_phi_reg(ctx, &v);
			p2->values[k++] = v;
		}
		k = 0;
		for_iter(ereg,bfrom,p->vals)
			p2->blocks[k++] = bfrom->id;
	}
}

void hl_emit_remap_jumps( emit_ctx *ctx, void *_jumps, einstr *instrs, int *pos_map ) {
	int_arr jumps = *(int_arr*)_jumps;
	int i = 0;
	while( i < int_arr_count(jumps) ) {
		int pos = int_arr_get(jumps,i++);
		int target = int_arr_get(jumps,i++);
		einstr *e = instrs + pos;
		if( e->op == JUMP_TABLE ) {
			int *args = (int*)hl_emit_get_args(ctx, e);
			for(int k=0;k<e->nargs;k++)
				args[k] = pos_map[target + args[k]] - (pos + 1);
		} else
			e->size_offs = pos_map[target] - (pos + 1);
	}
	int_arr_reset((int_arr*)_jumps);
}

void hl_emit_flush( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	if( ctx->flushed ) return;
	ctx->flushed = true;
	ctx->pos_map[ctx->fun->nops] = ctx->emit_pos;
	ctx->current_block->end_pos = ctx->emit_pos;
	hl_emit_remap_jumps(ctx,&ctx->jump_regs, ctx->instrs, ctx->pos_map);
	jit->instrs = ctx->instrs;
	jit->instr_count = ctx->emit_pos;
	jit->emit_pos_map = ctx->pos_map;
	jit->phi_count = 0;
	jit->block_count = ctx->current_block->id + 1;
	jit->blocks = hl_zalloc(&jit->falloc,sizeof(eblock) * jit->block_count);
	jit->value_count = int_arr_count(ctx->values);
	jit->values_writes = ctx->values.values;
	jit->track_count = int_arr_count(ctx->values_track) >> 1;
	jit->values_track = ctx->values_track.values;
	jit->live_ends_count = int_arr_count(ctx->live_ends) >> 1;
	jit->live_ends = ctx->live_ends.values;
	for_iter(blocks,b,ctx->blocks)
		emit_write_block(ctx,b);
	{
		eblock *cur_loop = NULL;
		for(int b=0;b<jit->block_count;b++) {
			eblock *bl = jit->blocks + b;
			while( cur_loop != NULL && bl->start_pos > cur_loop->loop_end )
				cur_loop = cur_loop->loop_parent;
			int new_loop_end = -1;
			for(int k=0;k<bl->pred_count;k++) {
				eblock *pred = jit->blocks + bl->preds[k];
				if( pred->start_pos > bl->start_pos && pred->end_pos - 1 > new_loop_end )
					new_loop_end = pred->end_pos - 1;
			}
			if( new_loop_end > 0 ) {
				bl->loop_end = new_loop_end;
				bl->loop_parent = cur_loop;
				cur_loop = bl;
			} else {
				bl->loop_end = 0;
				bl->loop_parent = cur_loop;
			}
		}
	}
}

void hl_emit_reg_iter( jit_ctx *jit, einstr *e, void *ctx, void (*iter_reg)( void *, ereg * ) ) {
	switch( e->op ) {
	case CALL_REG:
		iter_reg(ctx,&e->a);
	case CALL_FUN:
	case CALL_PTR:
		{
			int i;
			ereg *args = hl_emit_get_args(jit->emit, e);
			for(i=0;i<e->nargs;i++)
				iter_reg(ctx, args + i);
		}
		break;
	case LOAD_CONST:
	case PUSH_CONST:
	case PUSH_ADDR:
		// skip
		break;
	default:
		if( !IS_NULL(e->a) ) {
			iter_reg(ctx,&e->a);
			if( !IS_NULL(e->b) )
				iter_reg(ctx,&e->b);
		}
		break;
	}
}

ereg **hl_emit_get_regs( einstr *e, int *count ) {
	static ereg *tmp[2];
	int k = 0;
	switch( e->op ) {
	case CALL_REG:
	case CALL_FUN:
	case CALL_PTR:
		jit_assert();
		break;
	case LOAD_CONST:
	case PUSH_CONST:
	case PUSH_ADDR:
		// skip
		break;
	default:
		if( !IS_NULL(e->a) ) {
			tmp[k++] = &e->a;
			if( !IS_NULL(e->b) )
				tmp[k++] = &e->b;
		}
		break;
	}
	*count = k;
	return tmp;
}

static void hl_emit_clean_phis( emit_ctx *ctx ) {
	for(int i=0;i<ctx->phi_count;i++) {
		tmp_phi *p = ctx->phis[i];
		tmp_phi *cur = p;
		ereg r;
		while( true ) {
			cur->opt = false;
			r = optimize_phi_rec(ctx,cur);
			if( r >= 0 || r == cur->value ) break;
			cur = GET_PHI(r);
		}
		p->target = r;
	}
	int new_phis = 0;
	for(int i=0;i<ctx->phi_count;i++) {
		tmp_phi *p = ctx->phis[i];
		if( p->target == p->value )
			p->final_id = ++new_phis;
		else
			p->final_id = -1;
	}
	for(int i=0;i<ctx->emit_pos;i++)
		hl_emit_reg_iter(ctx->jit, ctx->instrs + i, ctx, (void*)remap_phi_reg);
}

static void emit_null_checks( emit_ctx *ctx ) {
	int count = int_arr_count(ctx->null_checks);
	for(int i=0;i<count;i+=2) {
		int jthrow = int_arr_get(ctx->null_checks,i);
		int hashed_name = int_arr_get(ctx->null_checks,i+1);
		// like patch_jump, but the block was not split at the jump so it may still be the current one
		emit_block *from = find_block_at(ctx, jthrow);
		if( !from ) jit_assert();
		bool after_block = ctx->current_block->start_pos == ctx->emit_pos-1;
		ctx->instrs[jthrow].size_offs = ctx->emit_pos - (after_block?1:0) - (jthrow + 1);
		if( !after_block && !split_block(ctx) ) jit_assert();
		block_add_pred(ctx, ctx->current_block, from);
		if( hashed_name ) {
			einstr *e = emit_instr(ctx, PUSH_CONST);
			e->mode = M_PTR;
			e->value = hashed_name;
		}
		einstr *e = emit_instr(ctx, PUSH_ADDR);
		e->mode = M_PTR;
		e->size_offs = jthrow - (ctx->emit_pos - 1);
		emit_native_call(ctx, hashed_name ? (void*)hl_jit_null_field_access : (void*)hl_null_access, NULL, 0, NULL);
	}
}

void hl_emit_function( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	hl_function *f = jit->fun;
	int i;
	ctx->mod = jit->mod;
	ctx->fun = f;
	ctx->emit_pos = 0;
	ctx->trap_count = 0;
	ctx->trap_pops = 0;
	ctx->phi_count = 0;
	ctx->current_assign = 0;
	ctx->in_args = false;
	ctx->flushed = false;
	int_arr_free(&ctx->args_data);
	int_arr_free(&ctx->jump_regs);
	int_arr_free(&ctx->values);
	int_arr_free(&ctx->null_checks);
	int_arr_free(&ctx->values_track);
	int_arr_free(&ctx->live_ends);
	int_arr_free(&ctx->debug_live);
	blocks_free(&ctx->blocks);
	int_arr_add(ctx->values,-1);
	ctx->current_block = alloc_block(ctx);
	ctx->current_block->sealed = true;
	ctx->arrival_points = NULL;
	emit_debug("---- begin [%X] ----\n",f->findex);
	if( f->nregs > ctx->max_regs ) {
		free(ctx->vregs);
		ctx->vregs = (vreg*)malloc(sizeof(vreg) * (f->nregs + 1));
		if( ctx->vregs == NULL ) jit_assert();
		for(i=0;i<f->nregs;i++)
			R(i)->id = i;
		ctx->max_regs = f->nregs;
	}

	if( f->nops >= ctx->pos_map_size ) {
		free(ctx->pos_map);
		ctx->pos_map = (int*)malloc(sizeof(int) * (f->nops+1));
		if( ctx->pos_map == NULL ) jit_assert();
		ctx->pos_map_size = f->nops + 1;
	}

	for(i=0;i<f->nregs;i++) {
		vreg *r = R(i);
		r->t = f->regs[i];
		r->write_pos = -1;
		r->scope_end = SCOPE_NONE;
	}

	emit_gen_size(ctx, BLOCK, 0);
	emit_gen(ctx,ENTER,UNUSED,UNUSED,M_NONE);
	ctx->op_pos = 0;
	ctx->in_args = true;
	for(i=0;i<f->type->fun->nargs;i++) {
		hl_type *t = f->type->fun->args[i];
		ereg r = emit_gen(ctx, LOAD_ARG, UNUSED, UNUSED, hl_type_mode(t));
		STORE(R(i), r);
		// track every argument by its index : the compiler emits no assign for `this`,
		// so assigns cannot be paired with arguments positionally
		int_arr_add(ctx->values_track,-(i+2));
		int_arr_add(ctx->values_track,r);
		if( ctx->mod->debug ) {
			int_arr_add(ctx->live_ends,r);
			int_arr_add(ctx->live_ends,-1);
		}
	}
	ctx->in_args = false;
	// skip the arguments and captures assigns, they are not op positions
	while( ctx->current_assign < f->nassigns && ASSIGN_POS(f,ctx->current_assign) < 0 )
		ctx->current_assign++;

	for(int op_pos=0;op_pos<f->nops;op_pos++) {
		ctx->op_pos = op_pos;
		while( ctx->current_assign < f->nassigns && ASSIGN_POS(f,ctx->current_assign) < op_pos )
			ctx->current_assign++;
		if( ctx->emit_pos > 0 && ctx->instrs[ctx->emit_pos-1].op == BLOCK )
			ctx->pos_map[op_pos] = ctx->emit_pos-1;
		else
			ctx->pos_map[op_pos] = ctx->emit_pos;
		if( ctx->arrival_points ) {
			if( ctx->arrival_points->id < op_pos )
				jit_assert();
			while( ctx->arrival_points && ctx->arrival_points->id == op_pos && !split_block(ctx) ) {
				emit_block *b = ctx->arrival_points->ptr;
				for_iter(blocks,bp,ctx->current_block->preds) {
					if( b == bp ) { b = NULL; break; }
				}
				if( b ) block_add_pred(ctx, ctx->current_block, b);
				ctx->arrival_points = ctx->arrival_points->next;
			}
			if( ctx->trap_count && ctx->traps[ctx->trap_count-1].target == ctx->op_pos )
				ctx->trap_count--;
			if( ctx->mod->debug && f->ops[op_pos].op != OLabel && blocks_count(ctx->current_block->preds) > 1 )
				emit_debug_scope_phis(ctx);
		}
		if( f->ops[op_pos].op != OEndTrap && f->ops[op_pos].op != ONop )
			ctx->trap_pops = 0;
		emit_opcode(ctx,f->ops + op_pos);
	}
	// emit a break if we're not supposed to reach here : will fix RtlUnwind on windows too.
	if( f->nops == 0 || f->ops[f->nops-1].op != ORet )
		BREAK();
	if( ctx->arrival_points )
		jit_assert();

	emit_null_checks(ctx);
	hl_emit_clean_phis(ctx);
	hl_emit_flush(ctx->jit);
	if( ctx->wait_seal ) jit_assert();
}

void hl_emit_alloc( jit_ctx *jit ) {
	emit_ctx *ctx = (emit_ctx*)malloc(sizeof(emit_ctx));
	if( ctx == NULL ) jit_assert();
	memset(ctx,0,sizeof(emit_ctx));
	ctx->jit = jit;
	jit->emit = ctx;
	if( sizeof(einstr) != 16 ) jit_assert();
	jit_dyn_bool_values[0].t = &hlt_bool;
	jit_dyn_bool_values[1].t = &hlt_bool;
	jit_dyn_bool_values[0].v.b = false;
	jit_dyn_bool_values[1].v.b = true;
}

void hl_emit_free( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	free(ctx->vregs);
	free(ctx->instrs);
	free(ctx->pos_map);
	free(ctx);
	jit->emit = NULL;
}

void hl_emit_final( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	vclosure *l = ctx->closure_list;
	while( l ) {
		vclosure *n = (vclosure*)l->value;
		l->value = NULL;
		l->fun = jit->final_code + (int_val)jit->mod->functions_ptrs[(int_val)l->fun];
		l = n;
	}
	ctx->closure_list = NULL;
}

static bool seal_block_rec( emit_ctx *ctx, emit_block *b, int target ) {
	if( b->start_pos < target )
		return false;
	if( b->start_pos == target ) {
		b->wait_nexts--;
		block_add_pred(ctx, b, ctx->current_block);
		while( b && b->wait_nexts == 0 && ctx->wait_seal == b ) {
			seal_block(ctx,b);
			b = b->wait_seal_next;
			ctx->wait_seal = b;
		}
		return true;
	}
	for_iter(blocks,p,b->preds)
		if( p->start_pos < b->start_pos && seal_block_rec(ctx,p,target) )
			return true;
	return false;
}

static void register_block_jump( emit_ctx *ctx, int offs, bool cond ) {
	int jidx = ctx->emit_pos;
	emit_gen(ctx, cond ? JCOND : JUMP, UNUSED, UNUSED, 0);
	register_jump(ctx, jidx, offs);
	if( offs < 0 ) {
		int target = ctx->pos_map[ctx->op_pos + 1 + offs];
		emit_block *b = ctx->current_block;
		if( !seal_block_rec(ctx, b, target) ) jit_assert();
	}
}

static void prepare_loop_block( emit_ctx *ctx ) {
	emit_block *b = ctx->current_block;
	// gather all backward jumps to know when the block will be finished
	for(int i=ctx->op_pos+1;i<ctx->fun->nops;i++) {
		hl_opcode *op = &ctx->fun->ops[i];
		int offs = 0;
		switch( op->op ) {
		case OJFalse:
		case OJTrue:
		case OJNotNull:
		case OJNull:
			offs = op->p2;
			break;
		case OJAlways:
			offs = op->p1;
			break;
		case OJEq:
		case OJNotEq:
		case OJSLt:
		case OJSGte:
		case OJSLte:
		case OJSGt:
		case OJULt:
		case OJUGte:
		case OJNotLt:
		case OJNotGte:
			offs = op->p3;
			break;
		default:
			break;
		}
		if( offs < 0 && i + 1 + offs == ctx->op_pos ) {
			emit_debug("  WAIT @%X\n",i);
			b->wait_nexts++;
			if( b->sealed ) {
				b->sealed = false;
				b->wait_seal_next = ctx->wait_seal;
				ctx->wait_seal = b;
			}
		}
	}
}

static void emit_jump_dyn( emit_ctx *ctx, hl_op op, hl_type *at, ereg a, hl_type *bt, ereg b, int offset ) {
	if( at->kind == HDYN || bt->kind == HDYN || at->kind == HFUN || bt->kind == HFUN ) {
		ereg args[2] = { a, b };
		ereg ret = emit_native_call(ctx,hl_dyn_compare,args,2,&hlt_i32);
		if( op == OJSGt || op == OJSGte ) {
			emit_cmp(ctx, ret, LOAD_CONST(hl_invalid_comparison,&hlt_i32), OJEq);
			int jinvalid = emit_jump(ctx, true);
			emit_test(ctx, ret, op);
			register_block_jump(ctx, offset, true);
			patch_jump(ctx, jinvalid);
			return;
		}
		emit_test(ctx, ret, op);
		// continue
	} else switch( at->kind ) {
	case HTYPE:
		{
			ereg args[2] = { a, b };
			ereg ret = emit_native_call(ctx,hl_same_type,args,2,&hlt_bool);
			emit_test(ctx, emit_gen_ext(ctx,UNOP,ret,UNUSED,M_I32,ONot), op);
		}
		break;
	case HNULL:
		{
			if( op == OJEq ) {
				// if( a == b || (a && b && a->v == b->v) ) goto
				emit_cmp(ctx,a,b,OJEq);
				register_block_jump(ctx,offset,true);
				emit_test(ctx,a,OJNull);
				int ja = emit_jump(ctx,true);
				emit_test(ctx,b,OJNull);
				int jb = emit_jump(ctx,true);
				hl_type *vt = at->tparam;
				emit_cmp(ctx, LOAD_MEM(a,HDYN_VALUE,vt), LOAD_MEM(b,HDYN_VALUE,vt), OJEq);
				register_block_jump(ctx,offset,true);
				patch_jump(ctx,ja);
				patch_jump(ctx,jb);
			} else if( op == OJNotEq ) {
				// if( a != b && (!a || !b || a->v != b->v) ) goto
				emit_cmp(ctx,a,b,OJEq);
				int jeq = emit_jump(ctx,true);
				emit_test(ctx,a,OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_test(ctx,b,OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				hl_type *vt = at->tparam;
				emit_cmp(ctx, LOAD_MEM(a,HDYN_VALUE,vt), LOAD_MEM(b,HDYN_VALUE,vt), OJNotEq);
				register_block_jump(ctx,offset,true);
				patch_jump(ctx,jeq);
			} else
				jit_assert();
		}
		return;
	case HVIRTUAL:
		if( bt->kind == HOBJ ) {
			if( op == OJEq ) {
				// if( a == b || (a && a->value == b) ) goto
				emit_cmp(ctx, a, b, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_test(ctx, a, OJNull);
				int jnot = emit_jump(ctx, true);
				emit_cmp(ctx, LOAD_MEM_PTR(a,HL_WSIZE), b, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				patch_jump(ctx, jnot);
			} else if( op == OJNotEq ) {
				// if( a != b && (!a || a->value != b) ) goto
				emit_cmp(ctx, a, b, OJEq);
				int jsame = emit_jump(ctx, true);
				emit_test(ctx, a, OJNull);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_cmp(ctx, LOAD_MEM_PTR(a,HL_WSIZE), b, OJNotEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				patch_jump(ctx,jsame);
			} else
				jit_assert();
		} else {
			if( op == OJEq ) {
				// if( a == b || (a && b && a->value && a->value == b->value) ) goto
				emit_cmp(ctx, a, b, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_test(ctx, a, OJNull);
				int ja = emit_jump(ctx, true);
				emit_test(ctx, b, OJNull);
				int jb = emit_jump(ctx, true);
				ereg va = LOAD_MEM_PTR(a,HL_WSIZE);
				emit_test(ctx, va, OJNull);
				int jva = emit_jump(ctx, true);
				ereg vb = LOAD_MEM_PTR(b,HL_WSIZE);
				emit_cmp(ctx, va, vb, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				patch_jump(ctx,ja);
				patch_jump(ctx,jb);
				patch_jump(ctx,jva);
			} else if( op == OJNotEq ) {
				// if( a != b && (!a || !b || !a->value || a->value != b->value) ) goto
				emit_cmp(ctx, a, b, OJEq);
				int jeq1 = emit_jump(ctx, true);
				emit_test(ctx, a, OJNull);
				int ja = emit_jump(ctx, true);
				emit_test(ctx, b, OJNull);
				int jb = emit_jump(ctx, true);
				ereg va = LOAD_MEM_PTR(a,HL_WSIZE);
				emit_test(ctx, va, OJNull);
				int jva = emit_jump(ctx, true);
				ereg vb = LOAD_MEM_PTR(b,HL_WSIZE);
				emit_cmp(ctx, va, vb, OJEq);
				int jeq2 = emit_jump(ctx, true);
				split_block(ctx);
				patch_jump(ctx,ja);
				patch_jump(ctx,jb);
				patch_jump(ctx,jva);
				register_block_jump(ctx,offset,false);
				split_block(ctx);
				patch_jump(ctx,jeq1);
				patch_jump(ctx,jeq2);
			} else
				jit_assert();
		}
		return;
	case HOBJ:
	case HSTRUCT:
		if( bt->kind == HVIRTUAL ) {
			emit_jump_dyn(ctx,op,bt,b,at,a,offset); // inverse
			return;
		}
		if( hl_get_obj_rt(at)->compareFun ) {
			ereg args[] = {a,b};
			switch( op ) {
			case OJEq:
				{
					// if( a == b || (a && b && cmp(a,b) == 0) ) goto
					emit_cmp(ctx,a,b,OJEq);
					int jeq = emit_jump(ctx, true);
					emit_test(ctx,a,OJNull);
					int ja = emit_jump(ctx, true);
					emit_test(ctx,b,OJNull);
					int jb = emit_jump(ctx, true);
					emit_test(ctx, emit_compare_call(ctx,at,args),OJNotNull);
					int jcmp = emit_jump(ctx, true);
					patch_jump(ctx, jeq);
					register_block_jump(ctx, offset, false);
					split_block(ctx);
					patch_jump(ctx, ja);
					patch_jump(ctx, jb);
					patch_jump(ctx, jcmp);
				}
				break;
			case OJNotEq:
				{
					// if( a != b && (!a || !b || cmp(a,b) != 0) ) goto
					emit_cmp(ctx,a,b,OJEq);
					add_jump_target(ctx, 0);
					int jeq = emit_jump(ctx, true);
					emit_test(ctx,a,OJEq);
					register_block_jump(ctx,offset,true);
					split_block(ctx);
					emit_test(ctx,b,OJEq);
					register_block_jump(ctx,offset,true);
					split_block(ctx);
					emit_test(ctx, emit_compare_call(ctx,at,args),OJNotNull);
					register_block_jump(ctx,offset,true);
					patch_jump(ctx,jeq);
				}
				break;
			default:
				{
					// if( a && b && cmp(a,b) ~op~ 0 ) goto
					emit_test(ctx,a,OJNull);
					int ja = emit_jump(ctx, true);
					emit_test(ctx,b,OJNull);
					int jb = emit_jump(ctx, true);
					emit_cmp(ctx, emit_compare_call(ctx,at,args), LOAD_CONST(0,&hlt_i32),op);
					register_block_jump(ctx,offset,true);
					patch_jump(ctx,ja);
					patch_jump(ctx,jb);
				}
				break;
			}
			return;
		}
		// fallthrough
	default:
		emit_cmp(ctx, a, b, op);
		break;
	}
	register_block_jump(ctx, offset, true);
}

static void emit_opcode( emit_ctx *ctx, hl_opcode *o ) {
	vreg *dst = R(o->p1);
	vreg *ra = R(o->p2);
	vreg *rb = R(o->p3);
	hl_module *m = ctx->mod;
#ifdef HL_DEBUG
	int uid = (ctx->fun->findex << 16) | ctx->op_pos;
	__ignore(&uid);
#endif
	switch( o->op ) {
	case OMov:
	case OUnsafeCast:
		STORE(dst, emit_gen(ctx,MOV,LOAD(ra),UNUSED,hl_type_mode(ra->t)));
		break;
	case OInt:
		STORE(dst, LOAD_CONST(m->code->ints[o->p2], dst->t));
		break;
	case OBool:
		STORE(dst, LOAD_CONST(o->p2, &hlt_bool));
		break;
	case ONull:
		STORE(dst, LOAD_CONST(0, dst->t));
		break;
	case OFloat:
		{
			union {
				float f;
				double d;
				uint64 i;
			} v;
			if( dst->t->kind == HF32 ) {
				v.i = 0;
				v.f = (float)m->code->floats[o->p2];
			} else
				v.d = m->code->floats[o->p2];
			STORE(dst, LOAD_CONST(v.i, dst->t));
		}
		break;
	case OString:
		STORE(dst, LOAD_CONST_PTR(hl_get_ustring(m->code,o->p2)));
		break;
	case OBytes:
		{
			char *b = m->code->version >= 5 ? m->code->bytes + m->code->bytes_pos[o->p2] : m->code->strings[o->p2];
			STORE(dst,LOAD_CONST_PTR(b));
		}
		break;
	case OGetGlobal:
		{
			int offs = m->globals_indexes[o->p2];
			STORE(dst, LOAD_MEM_PTR(LOAD_CONST_PTR(m->globals_data),offs));
		}
		break;
	case OSetGlobal:
		{
			int offs = m->globals_indexes[o->p1];
			STORE_MEM(LOAD_CONST_PTR(m->globals_data),offs,LOAD(ra));
		}
		break;
	case OCall0:
		emit_call_fun(ctx, dst, o->p2, 0, NULL);
		break;
	case OCall1:
		emit_call_fun(ctx, dst, o->p2, 1, &o->p3);
		break;
	case OCall2:
		{
			int args[2] = { o->p3, (int)(int_val)o->extra };
			emit_call_fun(ctx, dst, o->p2, 2, args);
		}
		break;
	case OCall3:
		{
			int args[3] = { o->p3, o->extra[0], o->extra[1] };
			emit_call_fun(ctx, dst, o->p2, 3, args);
		}
		break;
	case OCall4:
		{
			int args[4] = { o->p3, o->extra[0], o->extra[1], o->extra[2] };
			emit_call_fun(ctx, dst, o->p2, 4, args);
		}
		break;
	case OCallN:
		emit_call_fun(ctx, dst, o->p2, o->p3, o->extra);
		break;
	case OSub:
	case OAdd:
	case OMul:
	case OSDiv:
	case OUDiv:
	case OShl:
	case OSShr:
	case OUShr:
	case OAnd:
	case OOr:
	case OXor:
	case OSMod:
	case OUMod:
		{
			ereg va = LOAD(ra);
			ereg vb = LOAD(rb);
			ereg r;
			if( (dst->t->kind == HF32 || dst->t->kind == HF64) && o->op == OSMod ) {
				ereg args[] = {va,vb};
				r = emit_native_call(ctx, dst->t->kind == HF32 ? (void*)fmodf : (void*)fmod, args, 2, dst->t);
			} else {
				r = emit_gen_ext(ctx, BINOP, va, vb, hl_type_mode(dst->t), o->op);
			}
			STORE(dst, r);
		}
		break;
	case ONeg:
		STORE(dst, emit_gen_ext(ctx, UNOP, LOAD(ra), UNUSED, hl_type_mode(dst->t), o->op));
		break;
	case ONot:
		STORE(dst, emit_gen_ext(ctx, UNOP, LOAD(ra), LOAD_CONST(1,&hlt_i32), hl_type_mode(dst->t), OXor));
		break;
	case OJFalse:
	case OJTrue:
	case OJNotNull:
	case OJNull:
		{
			emit_test(ctx, LOAD(dst), o->op);
			register_block_jump(ctx, o->p2, true);
			add_jump_target(ctx, 0);
		}
		break;
	case OJEq:
	case OJNotEq:
	case OJSLt:
	case OJSGte:
	case OJSLte:
	case OJSGt:
	case OJULt:
	case OJUGte:
	case OJNotLt:
	case OJNotGte:
		emit_jump_dyn(ctx,o->op,dst->t,LOAD(dst),ra->t,LOAD(ra),o->p3);
		add_jump_target(ctx, 0);
		break;
	case OJAlways:
		register_block_jump(ctx, o->p1, false);
		if( o->p1 == 0 ) add_jump_target(ctx, 0);
		break;
	case OToDyn:
		if( ra->t->kind == HBOOL ) {
			ereg arg = LOAD(ra);
			uint64 cval;
			if( emit_get_const(ctx, arg, &cval) )
				STORE(dst, LOAD_CONST_PTR(hl_emit_dyn_bools[cval ? 1 : 0]));
			else {
				ereg idx = emit_gen_ext(ctx, CONV, arg, UNUSED, M_PTR, M_UI8);
				ereg addr = OFFSET(LOAD_CONST_PTR(hl_emit_dyn_bools), idx, HL_WSIZE, 0);
				STORE(dst, LOAD_MEM_PTR(addr, 0));
			}
		} else {
			ereg arg = LOAD_CONST_PTR(ra->t);
			ereg ret = emit_native_call(ctx,hl_alloc_dynamic,&arg,1,&hlt_dyn);
			STORE_MEM(ret,HDYN_VALUE,LOAD(ra));
			STORE(dst, ret);
		}
		break;
	case OToSFloat:
	case OToInt:
	case OToUFloat:
		STORE(dst, emit_conv(ctx,LOAD(ra),hl_type_mode(ra->t),hl_type_mode(dst->t), o->op == OToUFloat));
		break;
	case ORet:
		emit_gen(ctx, RET, dst->t->kind == HVOID ? UNUSED : LOAD(dst), 0, M_NORET);
		patch_instr_mode(ctx, hl_type_mode(dst->t));
		break;
	case OIncr:
	case ODecr:
		STORE(dst, emit_gen_ext(ctx,UNOP,LOAD(dst),UNUSED,hl_type_mode(dst->t),o->op));
		break;
	case ONew:
		{
			ereg arg = UNUSED;
			void *allocFun = NULL;
			int nargs = 1;
			switch( dst->t->kind ) {
			case HOBJ:
			case HSTRUCT:
				allocFun = hl_alloc_obj;
				break;
			case HDYNOBJ:
				allocFun = hl_alloc_dynobj;
				nargs = 0;
				break;
			case HVIRTUAL:
				allocFun = hl_alloc_virtual;
				break;
			default:
				jit_assert();
			}
			if( nargs ) arg = LOAD_CONST_PTR(dst->t);
			STORE(dst, emit_native_call(ctx,allocFun,&arg,nargs,dst->t));
		}
		break;
	case OStackAlloc:
		emit_stack_alloc(ctx, o);
		break;
	case OInstanceClosure:
		{
			ereg args[3];
			args[0] = LOAD_CONST_PTR(m->code->functions[m->functions_indexes[o->p2]].type);
			args[1] = emit_load_fun(ctx, o->p2);
			args[2] = LOAD(rb);
			STORE(dst, emit_native_call(ctx,hl_alloc_closure_ptr,args,3,dst->t));
		}
		break;
	case OVirtualClosure:
		{
			hl_type *t = NULL;
			hl_type *ot = ra->t;
			while( t == NULL ) {
				int i;
				for(i=0;i<ot->obj->nproto;i++) {
					hl_obj_proto *pp = ot->obj->proto + i;
					if( pp->pindex == o->p3 ) {
						t = ot->obj->m->functions_types[pp->findex];
						break;
					}
				}
				ot = ot->obj->super;
			}
			ereg args[3];
			ereg obj = LOAD(ra);
			args[0] = LOAD_CONST_PTR(t);
			args[1] = LOAD_OBJ_METHOD(obj,o->p3);
			args[2] = obj;
			STORE(dst, emit_native_call(ctx,hl_alloc_closure_ptr,args,3,dst->t));
		}
		break;
	case OCallClosure:
		if( ra->t->kind == HDYN ) {
			int i;
			ereg st = emit_gen_size(ctx, ALLOC_STACK, o->p3 * HL_WSIZE);
			for(i=0;i<o->p3;i++) {
				vreg *r = R(o->extra[i]);
				if( !hl_is_dynamic(r->t) ) jit_assert();
				STORE_MEM(st,i*HL_WSIZE,LOAD(r));
			}
			ereg args[3];
			args[0] = LOAD(ra);
			args[1] = st;
			args[2] = LOAD_CONST(o->p3,&hlt_i32);
			emit_dyn_cast(ctx,emit_native_call(ctx,hl_dyn_call,args,3,dst->t),ra->t,dst);
		} else {
			ereg r = LOAD(ra);
			ereg *args = get_tmp_args(ctx,o->p3+1);
			// Code for if( c->hasValue ) c->fun(c->value,args) else c->fun(args)
			ereg has = LOAD_MEM(r,HL_WSIZE*2,&hlt_i32);
			emit_test(ctx, has, OJNull);
			int jidx = emit_jump(ctx, true);
			int i;
			args[0] = LOAD_MEM_PTR(r,HL_WSIZE * 3);
			for(i=0;i<o->p3;i++)
				args[i+1] = LOAD(R(o->extra[i]));
			ereg v1 = emit_dyn_call(ctx,LOAD_MEM_PTR(r,HL_WSIZE),args,o->p3 + 1,dst->t);
			STORE(dst, v1);
			int jend = emit_jump(ctx, false);
			patch_jump(ctx, jidx);
			for(i=0;i<o->p3;i++)
				args[i] = LOAD(R(o->extra[i]));
			ereg v2 = emit_dyn_call(ctx,LOAD_MEM_PTR(r,HL_WSIZE),args,o->p3,dst->t);
			STORE(dst, v2);
			patch_jump(ctx, jend);
		}
		break;
	case OStaticClosure:
		{
			vclosure *c = alloc_static_closure(ctx,o->p2);
			STORE(dst, LOAD_CONST_PTR(c));
		}
		break;
	case OField:
		{
			switch( ra->t->kind ) {
			case HOBJ:
			case HSTRUCT:
				{
					hl_runtime_obj *rt = hl_get_obj_rt(ra->t);
					ereg r = LOAD(ra);
					if( dst->t->kind == HSTRUCT ) {
						hl_type *ft = hl_obj_field_fetch(ra->t,o->p3)->t;
						if( ft->kind == HPACKED ) {
							STORE(dst,OFFSET(r, UNUSED, 0, rt->fields_indexes[o->p3]));
							break;
						}
					}
					STORE(dst, LOAD_MEM(r,rt->fields_indexes[o->p3],dst->t));
				}
				break;
			case HVIRTUAL:
				// code for : if( hl_vfields(o)[f] ) r = *hl_vfields(o)[f]; else r = hl_dyn_get(o,hash(field),vt)
				{
					ereg obj = LOAD(ra);
					ereg field = LOAD_MEM_PTR(obj,sizeof(vvirtual)+HL_WSIZE*o->p3);
					emit_test(ctx, field, OJNull);
					int jidx = emit_jump(ctx, true);
					ereg v1 = LOAD_MEM(field,0,dst->t);
					STORE(dst, v1);
					int jend = emit_jump(ctx, false);
					patch_jump(ctx, jidx);
					bool need_type = dyn_need_type(dst->t);
					ereg args[3];
					args[0] = obj;
					args[1] = LOAD_CONST(ra->t->virt->fields[o->p3].hashed_name,&hlt_i32);
					if( need_type ) args[2] = LOAD_CONST_PTR(dst->t);
					ereg v2 = emit_native_call(ctx,get_dynget(dst->t),args,need_type?3:2,dst->t);
					STORE(dst, v2);
					patch_jump(ctx, jend);
				}
				break;
			default:
				jit_assert();
				break;
			}
		}
		break;
	case OSetField:
		{
			switch( dst->t->kind ) {
			case HOBJ:
			case HSTRUCT:
				{
					ereg obj = LOAD(dst);
					ereg val = LOAD(rb);
					hl_runtime_obj *rt = hl_get_obj_rt(dst->t);
					int field_pos = rt->fields_indexes[o->p2];
					if( rb->t->kind == HSTRUCT ) {
						hl_type *ft = hl_obj_field_fetch(dst->t,o->p2)->t;
						if( ft->kind == HPACKED ) {
							emit_store_heap_struct(ctx, obj, field_pos, val, ft->tparam);
							break;
						}
					}
					emit_store_heap(ctx, obj, field_pos, val, rb->t);
				}
				break;
			case HVIRTUAL:
				// code for : if( hl_vfields(o)[f] ) *hl_vfields(o)[f] = v; else hl_dyn_set(o,hash(field),vt,v)
				{
					ereg obj = LOAD(dst);
					ereg val = LOAD(rb);
					ereg field = LOAD_MEM_PTR(obj,sizeof(vvirtual)+HL_WSIZE*o->p2);
					emit_test(ctx, field, OJNull);
					int jidx = emit_jump(ctx, true);
					emit_store_heap(ctx, field, 0, val, rb->t);
					int jend = emit_jump(ctx, false);
					patch_jump(ctx, jidx);
					bool need_type = dyn_need_type(rb->t);
					ereg args[4];
					args[0] = obj;
					args[1] = LOAD_CONST(dst->t->virt->fields[o->p2].hashed_name,&hlt_i32);
					if( need_type ) {
						args[2] = LOAD_CONST_PTR(rb->t);
						args[3] = val;
					} else {
						args[2] = val;
					}
					emit_native_call(ctx,get_dynset(rb->t),args,need_type?4:3,dst->t);
					patch_jump(ctx, jend);
				}
				break;
			default:
				jit_assert();
				break;
			}
		}
		break;
	case OGetThis:
		{
			vreg *r = R(0);
			ereg obj = LOAD(r);
			hl_runtime_obj *rt = hl_get_obj_rt(r->t);
			int field_pos = rt->fields_indexes[o->p2];
			if( dst->t->kind == HSTRUCT ) {
				hl_type *ft = hl_obj_field_fetch(r->t,o->p2)->t;
				if( ft->kind == HPACKED ) {
					STORE(dst, OFFSET(obj, UNUSED, 0, field_pos));
					break;
				}
			}
			STORE(dst, LOAD_MEM(obj, field_pos, dst->t));
		}
		break;
	case OSetThis:
		{
			vreg *r = R(0);
			ereg obj = LOAD(r);
			ereg val = LOAD(ra);
			hl_runtime_obj *rt = hl_get_obj_rt(r->t);
			int field_pos = rt->fields_indexes[o->p1];
			if( ra->t->kind == HSTRUCT ) {
				hl_type *ft = hl_obj_field_fetch(r->t,o->p1)->t;
				if( ft->kind == HPACKED ) {
					emit_store_heap_struct(ctx, obj, field_pos, val, ft->tparam);
					break;
				}
			}
			emit_store_heap(ctx, obj, field_pos, val, ra->t);
		}
		break;
	case OCallThis:
		{
			int i;
			int nargs = o->p3 + 1;
			ereg obj = LOAD(R(0));
			ereg *args = get_tmp_args(ctx, nargs);
			args[0] = obj;
			for(i=1;i<nargs;i++)
				args[i] = LOAD(R(o->extra[i-1]));
			ereg fun = LOAD_OBJ_METHOD(obj, o->p2);
			STORE(dst, emit_dyn_call(ctx,fun,args,nargs,dst->t));
		}
		break;
	case OCallMethod:
		{
			vreg *r = R(o->extra[0]);
			ereg obj = LOAD(r);
			switch( r->t->kind ) {
			case HOBJ:
				{
					int i;
					int nargs = o->p3;
					ereg *args = get_tmp_args(ctx, nargs);
					for(i=0;i<nargs;i++)
						args[i] = LOAD(R(o->extra[i]));
					ereg fun = LOAD_OBJ_METHOD(obj, o->p2);
					STORE(dst, emit_dyn_call(ctx,fun,args,nargs,dst->t));
				}
				break;
			case HVIRTUAL:
				// code for : if( (fun=hl_vfields(o)[f]) ) dst = fun(o->value,args...); else dst = hl_dyn_call_obj(o->value,ft,field,args,&ret)
				{
					vreg *_o = R(o->extra[0]);
					ereg obj = LOAD(_o);
					ereg fun = LOAD_MEM_PTR(obj,sizeof(vvirtual)+HL_WSIZE*o->p2);
					emit_test(ctx, fun, OJNull);
					int jidx = emit_jump(ctx, true);

					int nargs = o->p3;
					ereg *args = get_tmp_args(ctx, nargs);
					int i;
					args[0] = LOAD_MEM_PTR(obj,HL_WSIZE);
					for(i=1;i<nargs;i++)
						args[i] = LOAD(R(o->extra[i]));
					ereg v1 = emit_dyn_call(ctx,fun,args,nargs,dst->t);
					STORE(dst, v1);

					int jend = emit_jump(ctx, false);
					patch_jump(ctx, jidx);

					nargs = o->p3 - 1;
					ereg eargs = nargs == 0 ? LOAD_CONST_PTR(NULL) : emit_gen_size(ctx, ALLOC_STACK, nargs * HL_WSIZE);
					for(i=0;i<nargs;i++) {
						vreg *r = R(o->extra[i+1]);
						if( hl_is_ptr(r->t) )
							STORE_MEM(eargs,i*HL_WSIZE,LOAD(r));
						else
							STORE_MEM(eargs,i*HL_WSIZE,emit_gen(ctx, ADDRESS, LOAD(r), UNUSED, M_PTR));
					}
					bool need_dyn = !hl_is_ptr(dst->t) && dst->t->kind != HVOID;
					ereg edyn = need_dyn ? emit_gen_size(ctx, ALLOC_STACK, sizeof(vdynamic)) : LOAD_CONST_PTR(NULL);

					args = get_tmp_args(ctx, 5);
					args[0] = LOAD_MEM_PTR(obj,HL_WSIZE);
					args[1] = LOAD_CONST_PTR(_o->t->virt->fields[o->p2].t);
					args[2] = LOAD_CONST(_o->t->virt->fields[o->p2].hashed_name,&hlt_i32);
					args[3] = eargs;
					args[4] = edyn;

					ereg v2 = emit_native_call(ctx, hl_dyn_call_obj, args, 5, &hlt_bytes);
					if( need_dyn )
						STORE(dst, LOAD_MEM(edyn,HDYN_VALUE,dst->t));
					else
						STORE(dst, v2);
					patch_jump(ctx, jend);
				}
				break;
			default:
				jit_assert();
				break;
			}
		}
		break;
	case OThrow:
	case ORethrow:
		{
			ereg arg = LOAD(dst);
			emit_native_call(ctx, o->op == OThrow ? hl_throw : hl_rethrow, &arg, 1, NULL);
		}
		break;
	case OLabel:
		split_block(ctx);
		prepare_loop_block(ctx);
		if( ctx->mod->debug && (!ctx->current_block->sealed || blocks_count(ctx->current_block->preds) > 1) )
			emit_debug_scope_phis(ctx);
		break;
	case OGetI8:
	case OGetI16:
	case OGetMem:
		{
			hl_type *size_t = o->op == OGetI8 ? &hlt_ui8 : o->op == OGetI16 ? &hlt_ui16 : dst->t;
			ereg offs = OFFSET(LOAD(ra),LOAD(rb),1,0);
			ereg val = emit_load_mem(ctx, offs, 0, size_t, dst->t);
			STORE(dst, val);
		}
		break;
	case OSetI8:
	case OSetI16:
	case OSetMem:
		{
			ereg offs = OFFSET(LOAD(dst), LOAD(ra),1,0);
			ereg val = LOAD(rb);
			STORE_MEM(offs, 0, val);
			if( o->op != OSetMem ) patch_instr_mode(ctx, o->op == OSetI8 ? M_UI8 : M_UI16);
		}
		break;
	case OType:
		STORE(dst, LOAD_CONST_PTR(m->code->types[o->p2]));
		break;
	case OGetType:
		{
			ereg r = LOAD(ra);
			emit_test(ctx, r, OJNotNull);
			int jidx = emit_jump(ctx, true);
			ereg v1 = LOAD_CONST_PTR(&hlt_void);
			STORE(dst,v1);
			int jend = emit_jump(ctx, false);
			patch_jump(ctx, jidx);
			ereg v2 = LOAD_MEM_PTR(r,0);
			STORE(dst,v2);
			patch_jump(ctx, jend);
		}
		break;
	case OGetArray:
		{
			if( ra->t->kind == HABSTRACT ) {
				int osize;
				bool isPtr = dst->t->kind != HOBJ && dst->t->kind != HSTRUCT;
				if( isPtr )
					osize = HL_WSIZE; // a pointer into the carray
				else {
					hl_runtime_obj *rt = hl_get_obj_rt(dst->t);
					osize = rt->size; // a mem offset into it
				}
				ereg pos = (osize <= 8 && ((osize - 1) & osize) == 0) ? OFFSET(LOAD(ra), LOAD(rb), osize, 0) : OFFSET(LOAD(ra), emit_gen_ext(ctx,BINOP,LOAD(rb),MK_CONST(osize),M_I32,OMul),1,0);
				ereg val = isPtr ? LOAD_MEM_PTR(pos,0) : pos;
				STORE(dst, val);
			} else {
				ereg pos = OFFSET(LOAD(ra), LOAD(rb), hl_type_size(dst->t), sizeof(varray));
				STORE(dst, LOAD_MEM(pos,0,dst->t));
			}
		}
		break;
	case OSetArray:
		{
			if( dst->t->kind == HABSTRACT ) {
				int osize;
				bool isPtr = rb->t->kind != HOBJ && rb->t->kind != HSTRUCT;
				if( isPtr) {
					osize = HL_WSIZE;
				} else {
					hl_runtime_obj *rt = hl_get_obj_rt(rb->t);
					osize = rt->size;
				}
				ereg pos = (osize <= 8 && ((osize - 1) & osize) == 0) ? OFFSET(LOAD(dst), LOAD(ra), osize, 0) : OFFSET(LOAD(dst), emit_gen_ext(ctx,BINOP,LOAD(ra),MK_CONST(osize),M_I32,OMul),1,0);
				if( isPtr )
					emit_store_heap(ctx, pos, 0, LOAD(rb), rb->t);
				else
					emit_store_heap_struct(ctx, pos, 0, LOAD(rb), rb->t);
			} else  {
				ereg pos = OFFSET(LOAD(dst), LOAD(ra), hl_type_size(rb->t), sizeof(varray));
				emit_store_heap(ctx, pos, 0, LOAD(rb), rb->t);
			}
		}
		break;
	case OArraySize:
		STORE(dst, LOAD_MEM(LOAD(ra),HL_WSIZE*2,&hlt_i32));
		break;
	case ORef:
		STORE(dst, emit_gen(ctx, ADDRESS, LOAD(ra), UNUSED, M_PTR));
		break;
	case OUnref:
		STORE(dst, LOAD_MEM(LOAD(ra),0,dst->t));
		break;
	case OSetref:
		emit_store_heap(ctx, LOAD(dst), 0, LOAD(ra), ra->t);
		break;
	case ORefData:
		switch( ra->t->kind ) {
		case HARRAY:
			STORE(dst, OFFSET(LOAD(ra),UNUSED,0,sizeof(varray)));
			break;
		default:
			jit_assert();
		}
		break;
	case ORefOffset:
		STORE(dst, OFFSET(LOAD(ra),LOAD(rb), hl_type_size(dst->t->tparam),0));
		break;
	case OToVirtual:
		{
			ereg args[2];
			args[0] = LOAD_CONST_PTR(dst->t);
			args[1] = LOAD(ra);
			STORE(dst, emit_native_call(ctx,hl_to_virtual,args,2, dst->t));
		}
		break;
	case OMakeEnum:
		{
			ereg args[2];
			args[0] = LOAD_CONST_PTR(dst->t);
			args[1] = LOAD_CONST(o->p2,&hlt_i32);
			ereg en = emit_native_call(ctx, hl_alloc_enum, args, 2, dst->t);
			hl_enum_construct *c = &dst->t->tenum->constructs[o->p2];
			for(int i=0;i<c->nparams;i++)
				STORE_MEM(en, c->offsets[i], LOAD(R(o->extra[i])));
			STORE(dst, en);
		}
		break;
	case OEnumAlloc:
		{
			ereg args[2];
			args[0] = LOAD_CONST_PTR(dst->t);
			args[1] = LOAD_CONST(o->p2,&hlt_i32);
			STORE(dst, emit_native_call(ctx, hl_alloc_enum, args, 2, dst->t));
		}
		break;
	case OEnumField:
		{
			hl_enum_construct *c = &ra->t->tenum->constructs[o->p3];
			int slot = (int)(int_val)o->extra;
			STORE(dst, LOAD_MEM(LOAD(ra),c->offsets[slot], dst->t));
		}
		break;
	case OEnumIndex:
		STORE(dst, LOAD_MEM(LOAD(ra),HL_WSIZE,dst->t));
		break;
	case OSetEnumField:
		{
			hl_enum_construct *c = &dst->t->tenum->constructs[0];
			emit_store_heap(ctx, LOAD(dst), c->offsets[o->p2], LOAD(rb), rb->t);
		}
		break;
	case ONullCheck:
		{
			emit_test(ctx, LOAD(dst), OJNull);
			int jthrow = ctx->emit_pos;
			emit_gen(ctx, JCOND, UNUSED, UNUSED, M_NORET);

			// ----- DETECT FIELD ACCESS ----------------
			hl_function *f = ctx->fun;
			hl_opcode *next = f->ops + ctx->op_pos + 1;
			int hashed_name = 0;
			// skip const and operation between nullcheck and access
			while( (next < f->ops + f->nops - 1) && (next->op >= OInt && next->op <= ODecr) ) {
				next++;
			}
			if( (next->op == OField && next->p2 == o->p1) || (next->op == OSetField && next->p1 == o->p1) ) {
				int fid = next->op == OField ? next->p3 : next->p2;
				hl_obj_field *f = NULL;
				if( dst->t->kind == HOBJ || dst->t->kind == HSTRUCT )
					f = hl_obj_field_fetch(dst->t, fid);
				else if( dst->t->kind == HVIRTUAL )
					f = dst->t->virt->fields + fid;
				if( f == NULL ) jit_assert();
				hashed_name = f->hashed_name;
			} else if( (next->op >= OCall1 && next->op <= OCallN) && next->p3 == o->p1 ) {
				int fid = next->p2 < 0 ? -1 : m->functions_indexes[next->p2];
				if( fid >= 0 && fid < m->code->nfunctions ) {
					hl_function *cf = m->code->functions + fid;
					const uchar *name = fun_field_name(cf);
					hashed_name = hl_hash_gen(name, true);
				}
			}
			// -----------------------------------------
			int_arr_add(ctx->null_checks, jthrow);
			int_arr_add(ctx->null_checks, hashed_name);
		}
		break;
	case OSafeCast:
		emit_dyn_cast(ctx, LOAD(ra), ra->t, dst);
		break;
	case ODynGet:
		{
			bool need_type = dyn_need_type(dst->t);
			ereg args[3];
			args[0] = LOAD(ra);
			args[1] = LOAD_CONST(hl_hash_utf8(m->code->strings[o->p3]),&hlt_i32);
			if( need_type ) args[2] = LOAD_CONST_PTR(dst->t);
			STORE(dst, emit_native_call(ctx, get_dynget(dst->t), args, need_type ? 3 : 2, dst->t));
		}
		break;
	case ODynSet:
		{
			bool need_type = dyn_need_type(rb->t);
			ereg args[4];
			args[0] = LOAD(dst);
			args[1] = LOAD_CONST(hl_hash_gen(hl_get_ustring(m->code,o->p2),true),&hlt_i32);
			if( need_type ) {
				args[2] = LOAD_CONST_PTR(rb->t);
				args[3] = LOAD(rb);
			} else
				args[2] = LOAD(rb);
			emit_native_call(ctx, get_dynset(rb->t), args, need_type ? 4 : 3, &hlt_void);
		}
		break;
	case OTrap:
		{
			int trap_start = ctx->emit_pos;
			ereg st = emit_gen_size(ctx, ALLOC_STACK, sizeof(hl_trap_ctx));

			ereg thread, current_addr;
			static hl_thread_info *tinf = NULL;
			static hl_trap_ctx *trap = NULL;
#			ifndef HL_THREADS
			if( tinf == NULL ) tinf = hl_get_thread();
			current_addr = LOAD_CONST_PTR(&tinf->trap_current);
#			else
			thread = emit_native_call(ctx, hl_get_thread, NULL, 0, &hlt_bytes);
			current_addr = OFFSET(thread, UNUSED, 0, (int)(int_val)&tinf->trap_current);
#			endif
			STORE_MEM(st, (int)(int_val)&trap->prev, LOAD_MEM_PTR(current_addr,0));
			STORE_MEM(current_addr, 0, st);


			/*
				trap E,@catch
				catch g
				catch g2
				...
				@:catch

				// Before haxe 5
				This is a bit hackshish : we want to detect the type of exception filtered by the catch so we check the following
				sequence of HL opcodes:

				trap E,@catch
				...
				@catch:
				global R, _
				call _, ???(R,E)

				??? is expected to be hl.BaseType.check
			*/
			hl_function *f = ctx->fun;
			hl_opcode *cat = f->ops + ctx->op_pos + 1;
			hl_opcode *next = f->ops + ctx->op_pos + 1 + o->p2;
			hl_opcode *next2 = f->ops + ctx->op_pos + 2 + o->p2;
			void *addr = NULL;
			int offs = 0;
			if( cat->op == OCatch || (next->op == OGetGlobal && next2->op == OCall2 && next2->p3 == next->p1 && dst->id == (int)(int_val)next2->extra) ) {
				int gindex = cat->op == OCatch ? cat->p1 : next->p2;
				hl_type *gt = m->code->globals[gindex];
				while( gt->kind == HOBJ && gt->obj->super ) gt = gt->obj->super;
				if( gt->kind == HOBJ && gt->obj->nfields && gt->obj->fields[0].t->kind == HTYPE ) {
					addr = m->globals_data;
					offs = m->globals_indexes[gindex];
				}
			}
			void **tchecks = NULL;
			int count = 0;
			if( cat->op == OCatch && addr )
				while( cat[count + 1].op == OCatch ) count++;
			if( count ) {
				tchecks = hl_malloc(&m->ctx.alloc,sizeof(void*)*(count + 1));
				for(int i=0;i<count;i++)
					tchecks[i] = m->globals_data + m->globals_indexes[cat[i + 1].p1];
				tchecks[count] = NULL;
			}
			STORE_MEM(st, (int)(int_val)&trap->tcheck, addr ? LOAD_MEM_PTR(LOAD_CONST_PTR(addr),offs) : LOAD_CONST_PTR(NULL));
			STORE_MEM(st, (int)(int_val)&trap->tchecks, LOAD_CONST_PTR(tchecks));

			void *fun = SETJMP_FUN;
			ereg args[2];
			int nargs = 1;
			args[0] = st;
#if defined(HL_WIN) && defined(HL_64)
			// On Win64 setjmp actually takes two arguments
			// the jump buffer and the frame pointer (or the stack pointer if there is no FP)
			nargs = 2;
			args[1] = emit_gen(ctx,LEA,MK_STACK_REG(0),UNUSED,M_PTR);
#endif
			ereg ret = emit_native_call(ctx, fun, args, nargs, &hlt_i32);
			emit_test(ctx, ret, OJNull);
			int jskip = emit_jump(ctx, true);
			STORE(dst, tinf ? LOAD_CONST_PTR(&tinf->exc_value) : LOAD_MEM_PTR(thread,(int)(int_val)&tinf->exc_value));

			int jtrap = ctx->emit_pos;
			emit_gen(ctx, JUMP, UNUSED, UNUSED, 0);
			register_jump(ctx, jtrap, o->p2);
			emit_block *catch_from = ctx->current_block;
			split_block(ctx);
			patch_jump(ctx, jskip);

			if( ctx->trap_count == MAX_TRAPS ) jit_error("Too many try/catch depth");
			trap_inf *inf = &ctx->traps[ctx->trap_count++];
			inf->stack = st;
			inf->target = o->p2 + 1 + ctx->op_pos;
			inf->start = trap_start;
			inf->block = catch_from;
		}
		break;
	case OEndTrap:
		{
			if( ctx->trap_pops >= ctx->trap_count ) jit_assert();
			ereg st = ctx->traps[ctx->trap_count - 1 - ctx->trap_pops].stack;
			ctx->trap_pops++;

			ereg thread, current_addr;
			static hl_thread_info *tinf = NULL;
			static hl_trap_ctx *trap = NULL;
#			ifndef HL_THREADS
			if( tinf == NULL ) tinf = hl_get_thread();
			current_addr = LOAD_CONST_PTR(&tinf->trap_current);
#			else
			thread = emit_native_call(ctx, hl_get_thread, NULL, 0, &hlt_bytes);
			current_addr = OFFSET(thread, UNUSED, 0, (int)(int_val)&tinf->trap_current);
#			endif

			STORE_MEM(current_addr, 0, LOAD_MEM_PTR(st,(int)(int_val)&trap->prev));

			emit_instr(ctx, CATCH);
		}
		break;
	case OSwitch:
		{
			ereg v = LOAD(dst);
			int count = o->p2;
			int ncases = 0;
			for(int k=0;k<count;k++) {
				int offs = o->extra[k];
				if( offs < 0 ) jit_assert();
				if( offs ) ncases++;
			}
			if( ncases <= 3 ) {
				if( ncases == 0 ) break;
				// translate to tests with jumps
				for(int k=0;k<count;k++) {
					int offs = o->extra[k];
					if( offs == 0 ) continue;
					emit_cmp(ctx,v,LOAD_CONST(k,&hlt_i32),OJEq);
					register_block_jump(ctx, offs, true);
					if( --ncases )
						split_block(ctx);
					else
						add_jump_target(ctx, 0);
				}
				break;
			}
			emit_cmp(ctx,v,LOAD_CONST(count,&hlt_i32),OJUGte);
			add_jump_target(ctx, 0);
			int jdefault = emit_jump(ctx, true);
			int pos = ctx->emit_pos;
			einstr *e = emit_instr(ctx, JUMP_TABLE);
			e->a = v;
			patch_instr_mode(ctx, M_NORET);
			store_args(ctx,e,(ereg*)o->extra,count);
			register_jump(ctx, pos, 0);
			for(int k=0;k<count;k++) {
				int offs = o->extra[k];
				if( offs < 0 ) jit_assert();
				if( offs == 0 ) continue;
				add_jump_target(ctx, offs);
			}
			patch_jump(ctx, jdefault);
		}
		break;
	case OGetTID:
		STORE(dst, LOAD_MEM(LOAD(ra),0,&hlt_i32));
		break;
	case OAssert:
		emit_native_call(ctx, hl_jit_assert, NULL, 0, NULL);
		break;
	case ONop:
		break;
	case OPrefetch:
		{
			ereg r = LOAD(dst);
			if( o->p2 > 0 ) {
				switch( dst->t->kind ) {
				case HOBJ:
				case HSTRUCT:
					{
						hl_runtime_obj *rt = hl_get_obj_rt(dst->t);
						r = OFFSET(r, UNUSED, 0, rt->fields_indexes[o->p2-1]);
					}
					break;
				default:
					jit_assert();
					break;
				}
			}
			emit_gen_ext(ctx, PREFETCH, r, UNUSED, M_NONE, o->p3);
		}
		break;
	case OAsm:
		jit_assert();
		break;
	case OCatch:
		// Only used by OTrap typing
		break;
	default:
		jit_error(hl_op_name(o->op));
		break;
	}
}
