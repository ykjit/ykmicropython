/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2013, 2014 Damien P. George
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

// This code glues the code emitters to the runtime.

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

#include "py/emitglue.h"
#include "py/mphal.h"
#include "py/runtime0.h"
#include "py/bc.h"
#ifdef USE_YK
#include "py/bc0.h"
#endif
#include "py/objfun.h"
#include "py/profile.h"

#if MICROPY_DEBUG_VERBOSE // print debugging info
#define DEBUG_PRINT (1)
#define WRITE_CODE (1)
#define DEBUG_printf DEBUG_printf
#define DEBUG_OP_printf(...) DEBUG_printf(__VA_ARGS__)
#else // don't print debugging info
#define DEBUG_printf(...) (void)0
#define DEBUG_OP_printf(...) (void)0
#endif

#if MICROPY_DEBUG_PRINTERS
mp_uint_t mp_verbose_flag = 0;
#endif

mp_raw_code_t *mp_emit_glue_new_raw_code(void) {
    mp_raw_code_t *rc = m_new0(mp_raw_code_t, 1);
    rc->kind = MP_CODE_RESERVED;
    #if MICROPY_PY_SYS_SETTRACE
    rc->line_of_definition = 0;
    #endif
    return rc;
}

#ifdef USE_YK
typedef struct _mp_yk_opcode_t {
    uint8_t opcode;
    uint8_t size;
    mp_int_t arg;
} mp_yk_opcode_t;

static mp_yk_opcode_t mp_yk_opcode_decode(const byte *ip) {
    const byte *ip_start = ip;
    uint8_t opcode = *ip++;
    uint8_t opcode_format = MP_BC_FORMAT(opcode);
    mp_uint_t arg = 0;
    if (opcode_format == MP_BC_FORMAT_QSTR || opcode_format == MP_BC_FORMAT_VAR_UINT) {
        arg = *ip & 0x7f;
        if (opcode == MP_BC_LOAD_CONST_SMALL_INT && (arg & 0x40) != 0)
            arg |= (mp_uint_t)(-1) << 7;
        while ((*ip & 0x80) != 0)
            arg = (arg << 7) | (*++ip & 0x7f);
        ++ip;
    } else if (opcode_format == MP_BC_FORMAT_OFFSET) {
        if ((*ip & 0x80) == 0) {
            arg = *ip++;
            if (MP_BC_UNWIND_JUMP <= opcode && opcode <= MP_BC_POP_JUMP_IF_FALSE)
                arg -= 0x40;
        } else {
            arg = (ip[0] & 0x7f) | (ip[1] << 7);
            ip += 2;
            if (MP_BC_UNWIND_JUMP <= opcode && opcode <= MP_BC_POP_JUMP_IF_FALSE)
                arg -= 0x4000;
        }
    }
    if ((opcode & MP_BC_MASK_EXTRA_BYTE) == 0)
        ++ip;

    mp_yk_opcode_t op = { opcode, ip - ip_start, arg };
    return op;
}

#ifdef YKMP_DEBUG_STRS
static char *mp_yk_debug_str(qstr source_file, const byte *line_info,
    const byte *line_info_top, size_t bytecode_offset, const byte *bytecode_start,
    const byte *ip, mp_raw_code_t *const *child_table, const mp_module_constants_t *cm) {
    vstr_t vstr;
    mp_print_t print;
    vstr_init_print(&vstr, 64, &print);
    vstr_printf(&vstr, "%s:%u: ", qstr_str(source_file),
        (unsigned)mp_bytecode_get_source_line(line_info, line_info_top, bytecode_offset));
    mp_bytecode_print_str(&print, bytecode_start, ip, child_table, cm, NULL);

    size_t dstr_size = vstr.len + 1;
    char *dstr = m_new(char, dstr_size);
    memcpy(dstr, vstr_null_terminated_str(&vstr), dstr_size);
    vstr_clear(&vstr);
    return dstr;
}
#endif

YkLocation *mp_emit_glue_alloc_yk_locations(size_t bytecode_len, const byte *code_base,
    size_t code_info_size, size_t bytecode_size
    #ifdef YKMP_DEBUG_STRS
    , qstr source_file, mp_raw_code_t *const *child_table,
    const mp_module_constants_t *cm, char ***ykdstrs
    #endif
    ) {
    YkLocation *yklocs = m_new(YkLocation, bytecode_len);

    // Initialise all positions with null locations to start with.
    for (size_t idx = 0; idx < bytecode_len; idx++)
        yklocs[idx] = yk_location_null();
    #ifdef YKMP_DEBUG_STRS
    const byte *line_info = NULL;
    const byte *line_info_top = NULL;
    *ykdstrs = m_new0(char *, bytecode_len);
    const byte *prelude_ip = code_base;
    MP_BC_PRELUDE_SIG_DECODE(prelude_ip);
    MP_BC_PRELUDE_SIZE_DECODE(prelude_ip);
    line_info_top = prelude_ip + n_info;
    for (size_t idx = 0; idx < 1 + n_pos_args + n_kwonly_args; ++idx)
        prelude_ip = mp_decode_uint_skip(prelude_ip);
    line_info = prelude_ip;
    #endif
    // Then overwrite places traces can start with proper locations.
    const byte *ip = code_base + code_info_size;
    const byte *bytecode_end = ip + bytecode_size;
    while (ip < bytecode_end) {
        #ifdef YKMP_DEBUG_STRS
        size_t instruction_offset = ip - code_base;
        #endif
        mp_yk_opcode_t op = mp_yk_opcode_decode(ip);
        #ifdef YKMP_DEBUG_STRS
        (*ykdstrs)[instruction_offset] = mp_yk_debug_str(source_file,
            line_info, line_info_top, instruction_offset - code_info_size,
            code_base + code_info_size, ip, child_table, cm);
        #endif
        ip += op.size;
        if ((op.opcode == MP_BC_POP_JUMP_IF_TRUE
            || op.opcode == MP_BC_POP_JUMP_IF_FALSE
            || op.opcode == MP_BC_JUMP)
            && op.arg < 0) {
            mp_int_t target_offset = (ip - code_base) + op.arg;
            if ((mp_uint_t)target_offset >= code_info_size
                && (mp_uint_t)target_offset < code_info_size + bytecode_size) {
                if (yk_location_is_null(yklocs[target_offset])) {
                    yklocs[target_offset] = yk_location_new();
                    #ifdef YKMP_DEBUG_STRS
                    yk_location_set_debug_str(&yklocs[target_offset], (*ykdstrs)[target_offset]);
                    #endif
                }
            }
        }
    }
    yklocs[code_info_size] = yk_location_new();
    return yklocs;
}
#endif

void mp_emit_glue_assign_bytecode(mp_raw_code_t *rc, const byte *code,
    mp_raw_code_t **children,
    #if MICROPY_PERSISTENT_CODE_SAVE
    size_t len,
    uint16_t n_children,
    #endif
    #ifdef USE_YK
    YkLocation *yklocs,
    #ifdef YKMP_DEBUG_STRS
    char **ykdstrs,
    #endif
    #endif
    uint16_t scope_flags) {

    rc->kind = MP_CODE_BYTECODE;
    rc->is_generator = (scope_flags & MP_SCOPE_FLAG_GENERATOR) != 0;
    rc->fun_data = code;
#ifdef USE_YK
    rc->yklocs = yklocs;
    #ifdef YKMP_DEBUG_STRS
    rc->ykdstrs = ykdstrs;
    #endif
#endif
    rc->children = children;

    #if MICROPY_PERSISTENT_CODE_SAVE
    rc->fun_data_len = len;
    rc->n_children = n_children;
    #endif

    #if MICROPY_PY_SYS_SETTRACE
    mp_bytecode_prelude_t *prelude = &rc->prelude;
    mp_prof_extract_prelude(code, prelude);
    #endif

    #if DEBUG_PRINT
    #if !MICROPY_PERSISTENT_CODE_SAVE
    const size_t len = 0;
    #endif
    DEBUG_printf("assign byte code: code=%p len=" UINT_FMT " flags=%x\n", code, len, (uint)scope_flags);
    #endif
}

#if MICROPY_EMIT_INLINE_ASM || MICROPY_ENABLE_NATIVE_CODE
void mp_emit_glue_assign_native(mp_raw_code_t *rc, mp_raw_code_kind_t kind, const void *fun_data, mp_uint_t fun_len,
    mp_raw_code_t **children,
    #if MICROPY_PERSISTENT_CODE_SAVE
    uint16_t n_children,
    uint16_t prelude_offset,
    #endif
    uint16_t scope_flags, uint32_t asm_n_pos_args, uint32_t asm_type_sig
    ) {

    assert(kind == MP_CODE_NATIVE_PY || kind == MP_CODE_NATIVE_VIPER || kind == MP_CODE_NATIVE_ASM);

    // Some architectures require flushing/invalidation of the I/D caches,
    // so that the generated native code which was created in data RAM will
    // be available for execution from instruction RAM.
    #if defined(__thumb__) || defined(__thumb2__)
    #if __ICACHE_PRESENT == 1
    // Flush D-cache, so the code emitted is stored in RAM.
    MP_HAL_CLEAN_DCACHE(fun_data, fun_len);
    // Invalidate I-cache, so the newly-created code is reloaded from RAM.
    SCB_InvalidateICache();
    #endif
    #elif defined(__arm__)
    #if (defined(__linux__) && defined(__GNUC__)) || __ARM_ARCH == 7
    __builtin___clear_cache((void *)fun_data, (char *)fun_data + fun_len);
    #else
    // Flush I-cache and D-cache.
    asm volatile (
        "0:"
        "mrc p15, 0, r15, c7, c10, 3\n" // test and clean D-cache
        "bne 0b\n"
        "mov r0, #0\n"
        "mcr p15, 0, r0, c7, c7, 0\n" // invalidate I-cache and D-cache
        : : : "r0", "cc");
    #endif
    #elif defined(__riscv) && defined(MP_HAL_CLEAN_DCACHE)
    // Flush the D-cache.
    MP_HAL_CLEAN_DCACHE(fun_data, fun_len);
    #endif

    rc->kind = kind;
    rc->is_generator = (scope_flags & MP_SCOPE_FLAG_GENERATOR) != 0;
    rc->fun_data = fun_data;

    #if MICROPY_PERSISTENT_CODE_SAVE
    rc->fun_data_len = fun_len;
    #endif
    rc->children = children;

    #if MICROPY_PERSISTENT_CODE_SAVE
    rc->n_children = n_children;
    rc->prelude_offset = prelude_offset;
    #endif

    #if MICROPY_EMIT_INLINE_ASM
    // These two entries are only needed for MP_CODE_NATIVE_ASM.
    rc->asm_n_pos_args = asm_n_pos_args;
    rc->asm_type_sig = asm_type_sig;
    #endif

    #if DEBUG_PRINT
    DEBUG_printf("assign native: kind=%d fun=%p len=" UINT_FMT " flags=%x\n", kind, fun_data, fun_len, (uint)scope_flags);
    for (mp_uint_t i = 0; i < fun_len; i++) {
        if (i > 0 && i % 16 == 0) {
            DEBUG_printf("\n");
        }
        DEBUG_printf(" %02x", ((const byte *)fun_data)[i]);
    }
    DEBUG_printf("\n");

    #if WRITE_CODE
    FILE *fp_write_code = fopen("out-code", "wb");
    fwrite(fun_data, fun_len, 1, fp_write_code);
    fclose(fp_write_code);
    #endif
    #else
    (void)fun_len;
    #endif
}
#endif

mp_obj_t mp_make_function_from_proto_fun(mp_proto_fun_t proto_fun, const mp_module_context_t *context, const mp_obj_t *def_args) {
    DEBUG_OP_printf("make_function_from_proto_fun %p\n", proto_fun);
    assert(proto_fun != NULL);

    // def_args must be MP_OBJ_NULL or a tuple
    assert(def_args == NULL || def_args[0] == MP_OBJ_NULL || mp_obj_is_type(def_args[0], &mp_type_tuple));

    // def_kw_args must be MP_OBJ_NULL or a dict
    assert(def_args == NULL || def_args[1] == MP_OBJ_NULL || mp_obj_is_type(def_args[1], &mp_type_dict));

    // USE_YK requires every bytecode function to retain its raw-code metadata,
    // in particular its mutable location table.
    #if (MICROPY_MODULE_FROZEN_MPY || MICROPY_PY_FUNCTION_ATTRS_CODE) && !defined(USE_YK)
    if (mp_proto_fun_is_bytecode(proto_fun)) {
        const uint8_t *bc = proto_fun;
        mp_obj_t fun = mp_obj_new_fun_bc(def_args, bc, context, NULL);
        MP_BC_PRELUDE_SIG_DECODE(bc);
        if (scope_flags & MP_SCOPE_FLAG_GENERATOR) {
            ((mp_obj_base_t *)MP_OBJ_TO_PTR(fun))->type = &mp_type_gen_wrap;
        }
        return fun;
    }
    #endif

    // the proto-function is a mp_raw_code_t
    const mp_raw_code_t *rc = proto_fun;

    // make the function, depending on the raw code kind
    mp_obj_t fun;
    switch (rc->kind) {
        #if MICROPY_ENABLE_NATIVE_CODE
        case MP_CODE_NATIVE_PY:
            fun = mp_obj_new_fun_native(def_args, rc->fun_data, context, rc->children);
            // Check for a generator function, and if so change the type of the object
            if (rc->is_generator) {
                ((mp_obj_base_t *)MP_OBJ_TO_PTR(fun))->type = &mp_type_native_gen_wrap;
            }
            break;
        case MP_CODE_NATIVE_VIPER:
            fun = mp_obj_new_fun_viper(rc->fun_data, context, rc->children);
            break;
        #endif
        #if MICROPY_EMIT_INLINE_ASM
        case MP_CODE_NATIVE_ASM:
            fun = mp_obj_new_fun_asm(rc->asm_n_pos_args, rc->fun_data, rc->asm_type_sig);
            break;
        #endif
        default:
            // rc->kind should always be set and BYTECODE is the only remaining case
            assert(rc->kind == MP_CODE_BYTECODE);
            fun = mp_obj_new_fun_bc(def_args, rc->fun_data, context, rc->children);
            // check for generator functions and if so change the type of the object
            if (rc->is_generator) {
                ((mp_obj_base_t *)MP_OBJ_TO_PTR(fun))->type = &mp_type_gen_wrap;
            }

            #if MICROPY_PY_SYS_SETTRACE || defined(USE_YK)
            mp_obj_fun_bc_t *self_fun = (mp_obj_fun_bc_t *)MP_OBJ_TO_PTR(fun);
            self_fun->rc = rc;
            #endif

            break;
    }

    return fun;
}

mp_obj_t mp_make_closure_from_proto_fun(mp_proto_fun_t proto_fun, const mp_module_context_t *context, mp_uint_t n_closed_over, const mp_obj_t *args) {
    DEBUG_OP_printf("make_closure_from_proto_fun %p " UINT_FMT " %p\n", proto_fun, n_closed_over, args);
    // make function object
    mp_obj_t ffun;
    if (n_closed_over & 0x100) {
        // default positional and keyword args given
        ffun = mp_make_function_from_proto_fun(proto_fun, context, args);
    } else {
        // default positional and keyword args not given
        ffun = mp_make_function_from_proto_fun(proto_fun, context, NULL);
    }
    // wrap function in closure object
    return mp_obj_new_closure(ffun, n_closed_over & 0xff, args + ((n_closed_over >> 7) & 2));
}
