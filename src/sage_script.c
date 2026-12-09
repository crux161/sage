/*
 * SAGE M11 Gameplay Scripting VM (sage_script.c).
 *
 * Pure C99 bytecode compiler + stack VM with:
 *   - 64-bit XXH64 hash-dispatched native registry (zero hardcoded addresses)
 *   - Cooperative fibers: yield, wait(seconds), wait_event("name")
 *   - Dev-host hot reload preserving live globals
 *   - 100% SageAllocator-backed, zero OS/stdio file I/O (KUMO/relibc safe)
 */
#include "sage/sage_script.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRIPT_MAX_CODE      4096u
#define SCRIPT_MAX_CONSTS    256u
#define SCRIPT_MAX_FUNCS     64u
#define SCRIPT_MAX_STACK     64u
#define SCRIPT_MAX_FRAMES    16u
#define SCRIPT_MAX_LOCALS    32u
#define SCRIPT_MAX_PARAMS    8u

typedef enum ScriptOp {
    OP_NOP = 0,
    OP_CONST,        /* imm_u32 = const index */
    OP_LOAD_GLOBAL,  /* imm_u64 = var name hash */
    OP_STORE_GLOBAL, /* imm_u64 = var name hash (peeks or pops) */
    OP_LOAD_LOCAL,   /* imm_u32 = slot offset from frame base */
    OP_STORE_LOCAL,  /* imm_u32 = slot offset from frame base */
    OP_POP,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_NEG,
    OP_NOT,
    OP_EQ,
    OP_NEQ,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE,
    OP_AND,
    OP_OR,
    OP_JMP,          /* imm_u32 = target ip */
    OP_JMP_FALSE,    /* pops cond, jumps to imm_u32 if falsy */
    OP_CALL_HASH,    /* imm_u64 = XXH64(name), imm_u32 = argc */
    OP_RETURN,       /* pops return value */
    OP_YIELD,        /* pauses fiber until next tick */
    OP_WAIT_TIME,    /* pops seconds, pauses fiber */
    OP_WAIT_EVENT,   /* pops event string, pauses fiber until event hash posted */
    OP_HALT
} ScriptOp;

typedef struct ScriptInstr {
    ScriptOp op;
    uint32_t imm_u32;
    uint64_t imm_u64;
} ScriptInstr;

typedef struct ScriptFuncDesc {
    uint64_t name_hash;
    char name[48];
    uint32_t entry_ip;
    uint32_t param_count;
    uint32_t local_count;
} ScriptFuncDesc;

typedef struct ScriptProgram {
    ScriptInstr code[SCRIPT_MAX_CODE];
    uint32_t code_count;
    SageScriptValue consts[SCRIPT_MAX_CONSTS];
    uint32_t const_count;
    ScriptFuncDesc funcs[SCRIPT_MAX_FUNCS];
    uint32_t func_count;
    uint32_t init_ip;
} ScriptProgram;

typedef struct ScriptNativeEntry {
    uint64_t name_hash;
    char name[64];
    SageScriptNativeFn fn;
    void* user_data;
} ScriptNativeEntry;

typedef struct ScriptGlobalEntry {
    uint64_t name_hash;
    char name[48];
    SageScriptValue value;
} ScriptGlobalEntry;

typedef struct ScriptCallFrame {
    uint32_t return_ip;
    uint32_t base_local;
    uint32_t local_count;
} ScriptCallFrame;

typedef struct ScriptFiber {
    SageFiberId id;
    SageFiberState state;
    uint64_t entry_fn_hash;
    uint32_t ip;
    float wait_timer_s;
    uint64_t wait_event_hash;
    SageScriptValue stack[SCRIPT_MAX_STACK];
    uint32_t sp;
    SageScriptValue locals[SCRIPT_MAX_LOCALS];
    ScriptCallFrame frames[SCRIPT_MAX_FRAMES];
    uint32_t frame_count;
} ScriptFiber;

struct SageScriptVm {
    SageAllocator allocator;
    SageScriptConfig cfg;
    ScriptProgram* prog;
    ScriptNativeEntry natives[SAGE_SCRIPT_MAX_NATIVES];
    uint32_t native_count;
    ScriptGlobalEntry globals[SAGE_SCRIPT_MAX_GLOBALS];
    uint32_t global_count;
    ScriptFiber fibers[SAGE_SCRIPT_MAX_FIBERS];
    SageFiberId next_fiber_id;
    char last_error[192];
    SageScriptStats stats;
};

uint64_t sage_script_hash_name(const char* name) {
    if (!name) return 0u;
    return (uint64_t)XXH64(name, strlen(name), 0x5A6E5C17uLL);
}

static void copy_str_safe(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= dst_size) n = dst_size - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int val_truthy(const SageScriptValue* v) {
    if (!v) return 0;
    if (v->type == SAGE_SCRIPT_VAL_NIL) return 0;
    if (v->type == SAGE_SCRIPT_VAL_NUMBER) return fabs(v->number) > 1e-12;
    return v->str[0] != '\0';
}

/* =========================================================================
 * Tokenizer & Recursive-Descent Bytecode Compiler
 * =========================================================================*/
typedef enum TokKind {
    TOK_EOF = 0,
    TOK_IDENT,
    TOK_NUMBER,
    TOK_STRING,
    TOK_KW_FN,
    TOK_KW_LET,
    TOK_KW_IF,
    TOK_KW_ELSE,
    TOK_KW_WHILE,
    TOK_KW_RETURN,
    TOK_KW_YIELD,
    TOK_KW_WAIT,
    TOK_KW_WAIT_EVENT,
    TOK_KW_TRUE,
    TOK_KW_FALSE,
    TOK_KW_NIL,
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_COMMA,
    TOK_SEMI,
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_PERCENT,
    TOK_BANG,
    TOK_ASSIGN,
    TOK_EQ,
    TOK_NEQ,
    TOK_LT,
    TOK_LE,
    TOK_GT,
    TOK_GE,
    TOK_AND,
    TOK_OR,
    TOK_ERROR
} TokKind;

typedef struct Token {
    TokKind kind;
    double num;
    char text[SAGE_SCRIPT_MAX_STR_LEN];
    uint32_t line;
} Token;

typedef struct Compiler {
    const char* src;
    size_t pos;
    uint32_t line;
    Token cur;
    ScriptProgram* prog;
    SageScriptVm* vm;
    int in_function;
    char local_names[SCRIPT_MAX_LOCALS][48];
    uint32_t local_count;
    int had_error;
    char err[192];
} Compiler;

static void comp_error(Compiler* c, const char* msg) {
    if (c->had_error) return;
    c->had_error = 1;
    snprintf(c->err, sizeof(c->err), "line %u: %s", c->line, msg ? msg : "syntax error");
}

static void next_token(Compiler* c) {
    for (;;) {
        char ch = c->src[c->pos];
        while (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (ch == '\n') c->line++;
            c->pos++;
            ch = c->src[c->pos];
        }
        if (ch == '/' && c->src[c->pos + 1u] == '/') {
            while (c->src[c->pos] && c->src[c->pos] != '\n') c->pos++;
            continue;
        }
        if (ch == '/' && c->src[c->pos + 1u] == '*') {
            c->pos += 2u;
            while (c->src[c->pos] && !(c->src[c->pos] == '*' && c->src[c->pos + 1u] == '/')) {
                if (c->src[c->pos] == '\n') c->line++;
                c->pos++;
            }
            if (c->src[c->pos]) c->pos += 2u;
            continue;
        }
        break;
    }

    Token t;
    memset(&t, 0, sizeof(t));
    t.line = c->line;
    char ch = c->src[c->pos];
    if (ch == '\0') { t.kind = TOK_EOF; c->cur = t; return; }

    if (isdigit((unsigned char)ch) || (ch == '.' && isdigit((unsigned char)c->src[c->pos + 1u]))) {
        char* endp = NULL;
        t.num = strtod(&c->src[c->pos], &endp);
        c->pos = (size_t)(endp - c->src);
        t.kind = TOK_NUMBER;
        c->cur = t;
        return;
    }

    if (ch == '"') {
        c->pos++;
        size_t len = 0u;
        while (c->src[c->pos] && c->src[c->pos] != '"') {
            char s = c->src[c->pos++];
            if (s == '\\' && c->src[c->pos]) {
                char e = c->src[c->pos++];
                if (e == 'n') s = '\n';
                else if (e == 't') s = '\t';
                else s = e;
            }
            if (len + 1u < sizeof(t.text)) t.text[len++] = s;
        }
        if (c->src[c->pos] == '"') c->pos++;
        else comp_error(c, "unterminated string literal");
        t.text[len] = '\0';
        t.kind = TOK_STRING;
        c->cur = t;
        return;
    }

    if (isalpha((unsigned char)ch) || ch == '_') {
        size_t len = 0u;
        while (isalnum((unsigned char)c->src[c->pos]) || c->src[c->pos] == '_') {
            if (len + 1u < sizeof(t.text)) t.text[len++] = c->src[c->pos];
            c->pos++;
        }
        t.text[len] = '\0';
        if (strcmp(t.text, "fn") == 0) t.kind = TOK_KW_FN;
        else if (strcmp(t.text, "let") == 0) t.kind = TOK_KW_LET;
        else if (strcmp(t.text, "if") == 0) t.kind = TOK_KW_IF;
        else if (strcmp(t.text, "else") == 0) t.kind = TOK_KW_ELSE;
        else if (strcmp(t.text, "while") == 0) t.kind = TOK_KW_WHILE;
        else if (strcmp(t.text, "return") == 0) t.kind = TOK_KW_RETURN;
        else if (strcmp(t.text, "yield") == 0) t.kind = TOK_KW_YIELD;
        else if (strcmp(t.text, "wait") == 0) t.kind = TOK_KW_WAIT;
        else if (strcmp(t.text, "wait_event") == 0) t.kind = TOK_KW_WAIT_EVENT;
        else if (strcmp(t.text, "true") == 0) t.kind = TOK_KW_TRUE;
        else if (strcmp(t.text, "false") == 0) t.kind = TOK_KW_FALSE;
        else if (strcmp(t.text, "nil") == 0) t.kind = TOK_KW_NIL;
        else t.kind = TOK_IDENT;
        c->cur = t;
        return;
    }

    c->pos++;
    char nxt = c->src[c->pos];
    switch (ch) {
        case '(': t.kind = TOK_LPAREN; break;
        case ')': t.kind = TOK_RPAREN; break;
        case '{': t.kind = TOK_LBRACE; break;
        case '}': t.kind = TOK_RBRACE; break;
        case ',': t.kind = TOK_COMMA; break;
        case ';': t.kind = TOK_SEMI; break;
        case '+': t.kind = TOK_PLUS; break;
        case '-': t.kind = TOK_MINUS; break;
        case '*': t.kind = TOK_STAR; break;
        case '/': t.kind = TOK_SLASH; break;
        case '%': t.kind = TOK_PERCENT; break;
        case '!':
            if (nxt == '=') { c->pos++; t.kind = TOK_NEQ; } else t.kind = TOK_BANG;
            break;
        case '=':
            if (nxt == '=') { c->pos++; t.kind = TOK_EQ; } else t.kind = TOK_ASSIGN;
            break;
        case '<':
            if (nxt == '=') { c->pos++; t.kind = TOK_LE; } else t.kind = TOK_LT;
            break;
        case '>':
            if (nxt == '=') { c->pos++; t.kind = TOK_GE; } else t.kind = TOK_GT;
            break;
        case '&':
            if (nxt == '&') { c->pos++; t.kind = TOK_AND; } else { t.kind = TOK_ERROR; comp_error(c, "expected '&&'"); }
            break;
        case '|':
            if (nxt == '|') { c->pos++; t.kind = TOK_OR; } else { t.kind = TOK_ERROR; comp_error(c, "expected '||'"); }
            break;
        default:
            t.kind = TOK_ERROR;
            comp_error(c, "unexpected character");
            break;
    }
    c->cur = t;
}

static int accept(Compiler* c, TokKind k) {
    if (c->cur.kind == k) { next_token(c); return 1; }
    return 0;
}

static void expect(Compiler* c, TokKind k, const char* msg) {
    if (!accept(c, k)) comp_error(c, msg);
}

static uint32_t emit(Compiler* c, ScriptOp op, uint32_t u32, uint64_t u64) {
    if (c->prog->code_count >= SCRIPT_MAX_CODE) {
        comp_error(c, "bytecode buffer overflow");
        return 0u;
    }
    uint32_t idx = c->prog->code_count++;
    c->prog->code[idx].op = op;
    c->prog->code[idx].imm_u32 = u32;
    c->prog->code[idx].imm_u64 = u64;
    return idx;
}

static uint32_t add_const(Compiler* c, const SageScriptValue* v) {
    if (c->prog->const_count >= SCRIPT_MAX_CONSTS) {
        comp_error(c, "constant pool overflow");
        return 0u;
    }
    uint32_t idx = c->prog->const_count++;
    c->prog->consts[idx] = *v;
    return idx;
}

static int find_local(const Compiler* c, const char* name) {
    if (!c->in_function) return -1;
    for (int i = (int)c->local_count - 1; i >= 0; --i) {
        if (strcmp(c->local_names[i], name) == 0) return i;
    }
    return -1;
}

static int add_local(Compiler* c, const char* name) {
    if (c->local_count >= SCRIPT_MAX_LOCALS) {
        comp_error(c, "too many local variables");
        return 0;
    }
    int idx = (int)c->local_count++;
    copy_str_safe(c->local_names[idx], sizeof(c->local_names[idx]), name);
    return idx;
}

static ScriptGlobalEntry* ensure_global_slot(SageScriptVm* vm, const char* name) {
    uint64_t h = sage_script_hash_name(name);
    for (uint32_t i = 0u; i < vm->global_count; ++i) {
        if (vm->globals[i].name_hash == h) return &vm->globals[i];
    }
    if (vm->global_count >= SAGE_SCRIPT_MAX_GLOBALS) return NULL;
    ScriptGlobalEntry* g = &vm->globals[vm->global_count++];
    g->name_hash = h;
    copy_str_safe(g->name, sizeof(g->name), name);
    g->value = sage_script_nil();
    return g;
}

static void parse_expr(Compiler* c);
static void parse_stmt(Compiler* c);

static void parse_primary(Compiler* c) {
    if (c->had_error) return;
    if (c->cur.kind == TOK_NUMBER) {
        SageScriptValue v = sage_script_num(c->cur.num);
        next_token(c);
        emit(c, OP_CONST, add_const(c, &v), 0u);
    } else if (c->cur.kind == TOK_STRING) {
        SageScriptValue v = sage_script_nil();
        v.type = SAGE_SCRIPT_VAL_STRING;
        copy_str_safe(v.str, sizeof(v.str), c->cur.text);
        next_token(c);
        emit(c, OP_CONST, add_const(c, &v), 0u);
    } else if (c->cur.kind == TOK_KW_TRUE) {
        SageScriptValue v = sage_script_num(1.0);
        next_token(c);
        emit(c, OP_CONST, add_const(c, &v), 0u);
    } else if (c->cur.kind == TOK_KW_FALSE) {
        SageScriptValue v = sage_script_num(0.0);
        next_token(c);
        emit(c, OP_CONST, add_const(c, &v), 0u);
    } else if (c->cur.kind == TOK_KW_NIL) {
        SageScriptValue v = sage_script_nil();
        next_token(c);
        emit(c, OP_CONST, add_const(c, &v), 0u);
    } else if (c->cur.kind == TOK_LPAREN) {
        next_token(c);
        parse_expr(c);
        expect(c, TOK_RPAREN, "expected ')'");
    } else if (c->cur.kind == TOK_IDENT) {
        char name[64];
        copy_str_safe(name, sizeof(name), c->cur.text);
        next_token(c);
        if (accept(c, TOK_LPAREN)) {
            uint32_t argc = 0u;
            if (c->cur.kind != TOK_RPAREN) {
                for (;;) {
                    parse_expr(c);
                    argc++;
                    if (!accept(c, TOK_COMMA)) break;
                }
            }
            expect(c, TOK_RPAREN, "expected ')' after call arguments");
            emit(c, OP_CALL_HASH, argc, sage_script_hash_name(name));
        } else {
            int loc = find_local(c, name);
            if (loc >= 0) {
                emit(c, OP_LOAD_LOCAL, (uint32_t)loc, 0u);
            } else {
                (void)ensure_global_slot(c->vm, name);
                emit(c, OP_LOAD_GLOBAL, 0u, sage_script_hash_name(name));
            }
        }
    } else {
        comp_error(c, "expected expression");
    }
}

static void parse_unary(Compiler* c) {
    if (accept(c, TOK_MINUS)) { parse_unary(c); emit(c, OP_NEG, 0u, 0u); }
    else if (accept(c, TOK_BANG)) { parse_unary(c); emit(c, OP_NOT, 0u, 0u); }
    else parse_primary(c);
}

static void parse_mul(Compiler* c) {
    parse_unary(c);
    while (!c->had_error) {
        if (accept(c, TOK_STAR)) { parse_unary(c); emit(c, OP_MUL, 0u, 0u); }
        else if (accept(c, TOK_SLASH)) { parse_unary(c); emit(c, OP_DIV, 0u, 0u); }
        else if (accept(c, TOK_PERCENT)) { parse_unary(c); emit(c, OP_MOD, 0u, 0u); }
        else break;
    }
}

static void parse_add(Compiler* c) {
    parse_mul(c);
    while (!c->had_error) {
        if (accept(c, TOK_PLUS)) { parse_mul(c); emit(c, OP_ADD, 0u, 0u); }
        else if (accept(c, TOK_MINUS)) { parse_mul(c); emit(c, OP_SUB, 0u, 0u); }
        else break;
    }
}

static void parse_rel(Compiler* c) {
    parse_add(c);
    while (!c->had_error) {
        if (accept(c, TOK_LT)) { parse_add(c); emit(c, OP_LT, 0u, 0u); }
        else if (accept(c, TOK_LE)) { parse_add(c); emit(c, OP_LE, 0u, 0u); }
        else if (accept(c, TOK_GT)) { parse_add(c); emit(c, OP_GT, 0u, 0u); }
        else if (accept(c, TOK_GE)) { parse_add(c); emit(c, OP_GE, 0u, 0u); }
        else break;
    }
}

static void parse_eq(Compiler* c) {
    parse_rel(c);
    while (!c->had_error) {
        if (accept(c, TOK_EQ)) { parse_rel(c); emit(c, OP_EQ, 0u, 0u); }
        else if (accept(c, TOK_NEQ)) { parse_rel(c); emit(c, OP_NEQ, 0u, 0u); }
        else break;
    }
}

static void parse_and(Compiler* c) {
    parse_eq(c);
    while (!c->had_error && accept(c, TOK_AND)) {
        parse_eq(c);
        emit(c, OP_AND, 0u, 0u);
    }
}

static void parse_or(Compiler* c) {
    parse_and(c);
    while (!c->had_error && accept(c, TOK_OR)) {
        parse_and(c);
        emit(c, OP_OR, 0u, 0u);
    }
}

static void parse_expr(Compiler* c) {
    parse_or(c);
}

static void parse_block(Compiler* c) {
    expect(c, TOK_LBRACE, "expected '{'");
    while (!c->had_error && c->cur.kind != TOK_RBRACE && c->cur.kind != TOK_EOF) {
        parse_stmt(c);
    }
    expect(c, TOK_RBRACE, "expected '}'");
}

static void parse_stmt(Compiler* c) {
    if (c->had_error) return;
    if (c->cur.kind == TOK_LBRACE) {
        parse_block(c);
        return;
    }
    if (accept(c, TOK_KW_LET)) {
        if (c->cur.kind != TOK_IDENT) { comp_error(c, "expected variable name after let"); return; }
        char name[48];
        copy_str_safe(name, sizeof(name), c->cur.text);
        next_token(c);
        if (accept(c, TOK_ASSIGN)) parse_expr(c);
        else { SageScriptValue z = sage_script_nil(); emit(c, OP_CONST, add_const(c, &z), 0u); }
        expect(c, TOK_SEMI, "expected ';' after let");
        if (c->in_function) {
            int loc = add_local(c, name);
            emit(c, OP_STORE_LOCAL, (uint32_t)loc, 0u);
        } else {
            (void)ensure_global_slot(c->vm, name);
            emit(c, OP_STORE_GLOBAL, 0u, sage_script_hash_name(name));
        }
        return;
    }
    if (accept(c, TOK_KW_IF)) {
        expect(c, TOK_LPAREN, "expected '(' after if");
        parse_expr(c);
        expect(c, TOK_RPAREN, "expected ')' after if condition");
        uint32_t jfalse = emit(c, OP_JMP_FALSE, 0u, 0u);
        parse_stmt(c);
        if (accept(c, TOK_KW_ELSE)) {
            uint32_t jend = emit(c, OP_JMP, 0u, 0u);
            c->prog->code[jfalse].imm_u32 = c->prog->code_count;
            parse_stmt(c);
            c->prog->code[jend].imm_u32 = c->prog->code_count;
        } else {
            c->prog->code[jfalse].imm_u32 = c->prog->code_count;
        }
        return;
    }
    if (accept(c, TOK_KW_WHILE)) {
        uint32_t loop_top = c->prog->code_count;
        expect(c, TOK_LPAREN, "expected '(' after while");
        parse_expr(c);
        expect(c, TOK_RPAREN, "expected ')' after while condition");
        uint32_t jexit = emit(c, OP_JMP_FALSE, 0u, 0u);
        parse_stmt(c);
        emit(c, OP_JMP, loop_top, 0u);
        c->prog->code[jexit].imm_u32 = c->prog->code_count;
        return;
    }
    if (accept(c, TOK_KW_YIELD)) {
        expect(c, TOK_SEMI, "expected ';' after yield");
        emit(c, OP_YIELD, 0u, 0u);
        return;
    }
    if (accept(c, TOK_KW_WAIT)) {
        expect(c, TOK_LPAREN, "expected '(' after wait");
        parse_expr(c);
        expect(c, TOK_RPAREN, "expected ')' after wait duration");
        expect(c, TOK_SEMI, "expected ';' after wait(...)");
        emit(c, OP_WAIT_TIME, 0u, 0u);
        return;
    }
    if (accept(c, TOK_KW_WAIT_EVENT)) {
        expect(c, TOK_LPAREN, "expected '(' after wait_event");
        parse_expr(c);
        expect(c, TOK_RPAREN, "expected ')' after wait_event name");
        expect(c, TOK_SEMI, "expected ';' after wait_event(...)");
        emit(c, OP_WAIT_EVENT, 0u, 0u);
        return;
    }
    if (accept(c, TOK_KW_RETURN)) {
        if (c->cur.kind != TOK_SEMI) parse_expr(c);
        else { SageScriptValue nil = sage_script_nil(); emit(c, OP_CONST, add_const(c, &nil), 0u); }
        expect(c, TOK_SEMI, "expected ';' after return");
        emit(c, OP_RETURN, 0u, 0u);
        return;
    }

    /* Assignment `ident = expr;` vs expression statement */
    if (c->cur.kind == TOK_IDENT) {
        size_t save_pos = c->pos;
        uint32_t save_line = c->line;
        Token save_tok = c->cur;
        char name[48];
        copy_str_safe(name, sizeof(name), c->cur.text);
        next_token(c);
        if (accept(c, TOK_ASSIGN)) {
            parse_expr(c);
            expect(c, TOK_SEMI, "expected ';' after assignment");
            int loc = find_local(c, name);
            if (loc >= 0) emit(c, OP_STORE_LOCAL, (uint32_t)loc, 0u);
            else {
                (void)ensure_global_slot(c->vm, name);
                emit(c, OP_STORE_GLOBAL, 0u, sage_script_hash_name(name));
            }
            return;
        }
        /* Roll back and parse as general expression statement */
        c->pos = save_pos;
        c->line = save_line;
        c->cur = save_tok;
    }

    parse_expr(c);
    expect(c, TOK_SEMI, "expected ';' after expression");
    emit(c, OP_POP, 0u, 0u);
}

static void parse_function(Compiler* c) {
    if (c->cur.kind != TOK_IDENT) { comp_error(c, "expected function name"); return; }
    if (c->prog->func_count >= SCRIPT_MAX_FUNCS) { comp_error(c, "too many functions"); return; }
    ScriptFuncDesc* fn = &c->prog->funcs[c->prog->func_count++];
    memset(fn, 0, sizeof(*fn));
    copy_str_safe(fn->name, sizeof(fn->name), c->cur.text);
    fn->name_hash = sage_script_hash_name(fn->name);
    next_token(c);

    c->in_function = 1;
    c->local_count = 0u;
    expect(c, TOK_LPAREN, "expected '(' after function name");
    if (c->cur.kind != TOK_RPAREN) {
        for (;;) {
            if (c->cur.kind != TOK_IDENT) { comp_error(c, "expected parameter name"); break; }
            if (fn->param_count >= SCRIPT_MAX_PARAMS) { comp_error(c, "too many parameters"); break; }
            (void)add_local(c, c->cur.text);
            fn->param_count++;
            next_token(c);
            if (!accept(c, TOK_COMMA)) break;
        }
    }
    expect(c, TOK_RPAREN, "expected ')' after parameter list");

    uint32_t jskip = emit(c, OP_JMP, 0u, 0u);
    fn->entry_ip = c->prog->code_count;
    parse_block(c);
    SageScriptValue nil = sage_script_nil();
    emit(c, OP_CONST, add_const(c, &nil), 0u);
    emit(c, OP_RETURN, 0u, 0u);
    fn->local_count = c->local_count;
    c->prog->code[jskip].imm_u32 = c->prog->code_count;
    c->in_function = 0;
    c->local_count = 0u;
}

static ScriptProgram* compile_program(SageScriptVm* vm, const char* source, char* out_err, size_t err_cap) {
    ScriptProgram* prog = (ScriptProgram*)sage_calloc(&vm->allocator, 1u, sizeof(*prog));
    if (!prog) { copy_str_safe(out_err, err_cap, "out of memory"); return NULL; }

    Compiler c;
    memset(&c, 0, sizeof(c));
    c.src = source;
    c.line = 1u;
    c.prog = prog;
    c.vm = vm;
    next_token(&c);

    prog->init_ip = 0u;
    while (!c.had_error && c.cur.kind != TOK_EOF) {
        if (accept(&c, TOK_KW_FN)) parse_function(&c);
        else parse_stmt(&c);
    }
    emit(&c, OP_HALT, 0u, 0u);

    if (c.had_error) {
        copy_str_safe(out_err, err_cap, c.err);
        sage_free(&vm->allocator, prog);
        return NULL;
    }
    return prog;
}

/* =========================================================================
 * VM Execution & Cooperative Fiber Scheduler
 * =========================================================================*/
static const ScriptFuncDesc* find_func_by_hash(const ScriptProgram* prog, uint64_t hash) {
    if (!prog) return NULL;
    for (uint32_t i = 0u; i < prog->func_count; ++i) {
        if (prog->funcs[i].name_hash == hash) return &prog->funcs[i];
    }
    return NULL;
}

static void exec_fiber(SageScriptVm* vm, ScriptFiber* f) {
    if (!vm || !vm->prog || !f || f->state != SAGE_FIBER_READY) return;
    const ScriptProgram* prog = vm->prog;
    uint32_t budget = vm->cfg.max_instructions_per_tick;

    while (budget-- > 0u && f->ip < prog->code_count) {
        const ScriptInstr ins = prog->code[f->ip++];
        vm->stats.total_instructions++;

        switch (ins.op) {
            case OP_NOP: break;
            case OP_CONST:
                if (f->sp < SCRIPT_MAX_STACK && ins.imm_u32 < prog->const_count) {
                    f->stack[f->sp++] = prog->consts[ins.imm_u32];
                }
                break;
            case OP_LOAD_GLOBAL: {
                SageScriptValue v = sage_script_nil();
                for (uint32_t i = 0u; i < vm->global_count; ++i) {
                    if (vm->globals[i].name_hash == ins.imm_u64) { v = vm->globals[i].value; break; }
                }
                if (f->sp < SCRIPT_MAX_STACK) f->stack[f->sp++] = v;
                break;
            }
            case OP_STORE_GLOBAL: {
                SageScriptValue v = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                for (uint32_t i = 0u; i < vm->global_count; ++i) {
                    if (vm->globals[i].name_hash == ins.imm_u64) { vm->globals[i].value = v; break; }
                }
                break;
            }
            case OP_LOAD_LOCAL: {
                uint32_t base = (f->frame_count > 0u) ? f->frames[f->frame_count - 1u].base_local : 0u;
                uint32_t slot = base + ins.imm_u32;
                SageScriptValue v = (slot < SCRIPT_MAX_LOCALS) ? f->locals[slot] : sage_script_nil();
                if (f->sp < SCRIPT_MAX_STACK) f->stack[f->sp++] = v;
                break;
            }
            case OP_STORE_LOCAL: {
                uint32_t base = (f->frame_count > 0u) ? f->frames[f->frame_count - 1u].base_local : 0u;
                uint32_t slot = base + ins.imm_u32;
                SageScriptValue v = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                if (slot < SCRIPT_MAX_LOCALS) f->locals[slot] = v;
                break;
            }
            case OP_POP:
                if (f->sp > 0u) f->sp--;
                break;
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV:
            case OP_MOD: {
                SageScriptValue b = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_num(0.0);
                SageScriptValue a = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_num(0.0);
                SageScriptValue r = sage_script_num(0.0);
                if (ins.op == OP_ADD && (a.type == SAGE_SCRIPT_VAL_STRING || b.type == SAGE_SCRIPT_VAL_STRING)) {
                    r.type = SAGE_SCRIPT_VAL_STRING;
                    char abuf[64], bbuf[64];
                    const char* sa = (a.type == SAGE_SCRIPT_VAL_STRING) ? a.str : (snprintf(abuf, sizeof(abuf), "%.2f", a.number), abuf);
                    const char* sb = (b.type == SAGE_SCRIPT_VAL_STRING) ? b.str : (snprintf(bbuf, sizeof(bbuf), "%.2f", b.number), bbuf);
                    snprintf(r.str, sizeof(r.str), "%s%s", sa, sb);
                } else {
                    if (ins.op == OP_ADD) r.number = a.number + b.number;
                    else if (ins.op == OP_SUB) r.number = a.number - b.number;
                    else if (ins.op == OP_MUL) r.number = a.number * b.number;
                    else if (ins.op == OP_DIV) r.number = (fabs(b.number) > 1e-12) ? (a.number / b.number) : 0.0;
                    else r.number = (fabs(b.number) > 1e-12) ? fmod(a.number, b.number) : 0.0;
                }
                if (f->sp < SCRIPT_MAX_STACK) f->stack[f->sp++] = r;
                break;
            }
            case OP_NEG:
                if (f->sp > 0u) f->stack[f->sp - 1u].number = -f->stack[f->sp - 1u].number;
                break;
            case OP_NOT:
                if (f->sp > 0u) {
                    int t = val_truthy(&f->stack[f->sp - 1u]);
                    f->stack[f->sp - 1u] = sage_script_num(t ? 0.0 : 1.0);
                }
                break;
            case OP_EQ:
            case OP_NEQ:
            case OP_LT:
            case OP_LE:
            case OP_GT:
            case OP_GE:
            case OP_AND:
            case OP_OR: {
                SageScriptValue b = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                SageScriptValue a = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                int res = 0;
                if (ins.op == OP_EQ || ins.op == OP_NEQ) {
                    int eq = 0;
                    if (a.type == b.type) {
                        if (a.type == SAGE_SCRIPT_VAL_NIL) eq = 1;
                        else if (a.type == SAGE_SCRIPT_VAL_NUMBER) eq = fabs(a.number - b.number) < 1e-9;
                        else eq = (strcmp(a.str, b.str) == 0);
                    }
                    res = (ins.op == OP_EQ) ? eq : !eq;
                } else if (ins.op == OP_LT) res = a.number < b.number;
                else if (ins.op == OP_LE) res = a.number <= b.number;
                else if (ins.op == OP_GT) res = a.number > b.number;
                else if (ins.op == OP_GE) res = a.number >= b.number;
                else if (ins.op == OP_AND) res = val_truthy(&a) && val_truthy(&b);
                else res = val_truthy(&a) || val_truthy(&b);
                if (f->sp < SCRIPT_MAX_STACK) f->stack[f->sp++] = sage_script_num(res ? 1.0 : 0.0);
                break;
            }
            case OP_JMP:
                f->ip = ins.imm_u32;
                break;
            case OP_JMP_FALSE: {
                SageScriptValue cond = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                if (!val_truthy(&cond)) f->ip = ins.imm_u32;
                break;
            }
            case OP_CALL_HASH: {
                uint32_t argc = ins.imm_u32;
                if (argc > SAGE_SCRIPT_MAX_ARGS) argc = SAGE_SCRIPT_MAX_ARGS;
                SageScriptValue args[SAGE_SCRIPT_MAX_ARGS];
                for (int k = (int)argc - 1; k >= 0; --k) {
                    args[k] = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                }
                const ScriptFuncDesc* sfn = find_func_by_hash(prog, ins.imm_u64);
                if (sfn && f->frame_count < SCRIPT_MAX_FRAMES) {
                    uint32_t base = (f->frame_count > 0u)
                        ? (f->frames[f->frame_count - 1u].base_local + f->frames[f->frame_count - 1u].local_count)
                        : 0u;
                    ScriptCallFrame* cf = &f->frames[f->frame_count++];
                    cf->return_ip = f->ip;
                    cf->base_local = base;
                    cf->local_count = sfn->local_count;
                    for (uint32_t p = 0u; p < sfn->param_count && base + p < SCRIPT_MAX_LOCALS; ++p) {
                        f->locals[base + p] = (p < argc) ? args[p] : sage_script_nil();
                    }
                    f->ip = sfn->entry_ip;
                } else {
                    SageScriptValue ret = sage_script_nil();
                    if (sage_script_call_native_hash(vm, ins.imm_u64, argc, args, &ret) != SAGE_OK) {
                        snprintf(vm->last_error, sizeof(vm->last_error),
                                 "unresolved function/native hash 0x%016llx",
                                 (unsigned long long)ins.imm_u64);
                    }
                    if (f->sp < SCRIPT_MAX_STACK) f->stack[f->sp++] = ret;
                }
                break;
            }
            case OP_RETURN: {
                SageScriptValue rv = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                if (f->frame_count > 0u) {
                    f->frame_count--;
                    f->ip = f->frames[f->frame_count].return_ip;
                    if (f->sp < SCRIPT_MAX_STACK) f->stack[f->sp++] = rv;
                } else {
                    f->state = SAGE_FIBER_FINISHED;
                    return;
                }
                break;
            }
            case OP_YIELD:
                vm->stats.total_yields++;
                return;
            case OP_WAIT_TIME: {
                SageScriptValue dur = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_num(0.0);
                f->wait_timer_s = (dur.number > 0.0) ? (float)dur.number : 0.0f;
                f->state = SAGE_FIBER_WAIT_TIME;
                vm->stats.total_yields++;
                return;
            }
            case OP_WAIT_EVENT: {
                SageScriptValue ev = (f->sp > 0u) ? f->stack[--f->sp] : sage_script_nil();
                f->wait_event_hash = (ev.type == SAGE_SCRIPT_VAL_STRING)
                    ? sage_script_hash_name(ev.str)
                    : (uint64_t)ev.number;
                f->state = SAGE_FIBER_WAIT_EVENT;
                vm->stats.total_yields++;
                return;
            }
            case OP_HALT:
                f->state = SAGE_FIBER_FINISHED;
                return;
        }
    }
}

/* =========================================================================
 * Public API
 * =========================================================================*/
SageScriptConfig sage_script_config_default(void) {
    SageScriptConfig c;
    c.max_instructions_per_tick = 4096u;
    c.max_fibers = 16u;
    return c;
}

SageScriptVm* sage_script_vm_create(const SageScriptConfig* config,
                                    const SageAllocator* allocator) {
    SageAllocator alloc = allocator ? *allocator : sage_allocator_default();
    SageScriptVm* vm = (SageScriptVm*)sage_calloc(&alloc, 1u, sizeof(*vm));
    if (!vm) return NULL;
    vm->allocator = alloc;
    vm->cfg = config ? *config : sage_script_config_default();
    if (vm->cfg.max_instructions_per_tick == 0u) vm->cfg.max_instructions_per_tick = 4096u;
    if (vm->cfg.max_fibers == 0u || vm->cfg.max_fibers > SAGE_SCRIPT_MAX_FIBERS) {
        vm->cfg.max_fibers = SAGE_SCRIPT_MAX_FIBERS;
    }
    vm->next_fiber_id = 1u;
    return vm;
}

void sage_script_vm_destroy(SageScriptVm* vm) {
    if (!vm) return;
    SageAllocator alloc = vm->allocator;
    if (vm->prog) sage_free(&alloc, vm->prog);
    sage_free(&alloc, vm);
}

SageResult sage_script_register_native(SageScriptVm* vm,
                                       const char* name,
                                       SageScriptNativeFn fn,
                                       void* user_data) {
    if (!vm || !name || !fn) return SAGE_ERR_ARGUMENT;
    uint64_t h = sage_script_hash_name(name);
    for (uint32_t i = 0u; i < vm->native_count; ++i) {
        if (vm->natives[i].name_hash == h) {
            vm->natives[i].fn = fn;
            vm->natives[i].user_data = user_data;
            return SAGE_OK;
        }
    }
    if (vm->native_count >= SAGE_SCRIPT_MAX_NATIVES) return SAGE_ERR_NOMEM;
    ScriptNativeEntry* e = &vm->natives[vm->native_count++];
    e->name_hash = h;
    copy_str_safe(e->name, sizeof(e->name), name);
    e->fn = fn;
    e->user_data = user_data;
    vm->stats.registered_natives = vm->native_count;
    return SAGE_OK;
}

SageResult sage_script_call_native_hash(SageScriptVm* vm,
                                        uint64_t name_hash,
                                        uint32_t argc,
                                        const SageScriptValue* argv,
                                        SageScriptValue* out_result) {
    if (!vm) return SAGE_ERR_ARGUMENT;
    for (uint32_t i = 0u; i < vm->native_count; ++i) {
        if (vm->natives[i].name_hash == name_hash) {
            vm->stats.native_calls++;
            SageScriptValue r = vm->natives[i].fn(vm, argc, argv, vm->natives[i].user_data);
            if (out_result) *out_result = r;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_script_load_source(SageScriptVm* vm,
                                   const char* module_name,
                                   const char* source_text) {
    (void)module_name;
    if (!vm || !source_text) return SAGE_ERR_ARGUMENT;
    vm->last_error[0] = '\0';
    ScriptProgram* prog = compile_program(vm, source_text, vm->last_error, sizeof(vm->last_error));
    if (!prog) return SAGE_ERR_ARGUMENT;
    if (vm->prog) sage_free(&vm->allocator, vm->prog);
    vm->prog = prog;

    /* Run top-level initialization statements immediately */
    ScriptFiber init_f;
    memset(&init_f, 0, sizeof(init_f));
    init_f.state = SAGE_FIBER_READY;
    init_f.ip = prog->init_ip;
    exec_fiber(vm, &init_f);
    vm->stats.total_globals = vm->global_count;
    return SAGE_OK;
}

SageResult sage_script_hot_reload(SageScriptVm* vm,
                                  const char* module_name,
                                  const char* new_source_text,
                                  const char* restart_entry_fn) {
    (void)module_name;
    if (!vm || !new_source_text) return SAGE_ERR_ARGUMENT;
    vm->last_error[0] = '\0';

    /* Snapshot live globals so hot-reload preserves gameplay state */
    ScriptGlobalEntry saved_globals[SAGE_SCRIPT_MAX_GLOBALS];
    uint32_t saved_count = vm->global_count;
    memcpy(saved_globals, vm->globals, sizeof(saved_globals));

    ScriptProgram* prog = compile_program(vm, new_source_text, vm->last_error, sizeof(vm->last_error));
    if (!prog) return SAGE_ERR_ARGUMENT;

    if (vm->prog) sage_free(&vm->allocator, vm->prog);
    vm->prog = prog;

    /* Execute top-level statements so newly added globals get defaults, then restore old values */
    ScriptFiber init_f;
    memset(&init_f, 0, sizeof(init_f));
    init_f.state = SAGE_FIBER_READY;
    init_f.ip = prog->init_ip;
    exec_fiber(vm, &init_f);

    for (uint32_t i = 0u; i < saved_count; ++i) {
        for (uint32_t j = 0u; j < vm->global_count; ++j) {
            if (vm->globals[j].name_hash == saved_globals[i].name_hash) {
                vm->globals[j].value = saved_globals[i].value;
                break;
            }
        }
    }

    /* Reset old fiber IPs cleanly and optionally re-spawn restart_entry_fn */
    for (uint32_t i = 0u; i < vm->cfg.max_fibers; ++i) {
        vm->fibers[i].state = SAGE_FIBER_DEAD;
    }
    if (restart_entry_fn && restart_entry_fn[0]) {
        (void)sage_script_spawn_fiber(vm, restart_entry_fn);
    }
    vm->stats.hot_reload_count++;
    vm->stats.total_globals = vm->global_count;
    return SAGE_OK;
}

SageResult sage_script_load_vfs(SageScriptVm* vm,
                                const char* module_name,
                                const SageVfs* vfs,
                                const char* vfs_path,
                                int32_t is_hot_reload,
                                const char* restart_entry_fn) {
    if (!vm || !vfs || !vfs_path) return SAGE_ERR_ARGUMENT;
    uint8_t* bytes = NULL;
    size_t sz = 0u;
    SageResult r = sage_vfs_read_all(vfs, vfs_path, &vm->allocator, &bytes, &sz);
    if (r != SAGE_OK || !bytes) return r;
    r = is_hot_reload
        ? sage_script_hot_reload(vm, module_name, (const char*)bytes, restart_entry_fn)
        : sage_script_load_source(vm, module_name, (const char*)bytes);
    sage_free(&vm->allocator, bytes);
    return r;
}

SageFiberId sage_script_spawn_fiber(SageScriptVm* vm, const char* fn_name) {
    if (!vm || !vm->prog || !fn_name) return 0u;
    uint64_t h = sage_script_hash_name(fn_name);
    const ScriptFuncDesc* fn = find_func_by_hash(vm->prog, h);
    if (!fn) return 0u;

    for (uint32_t i = 0u; i < vm->cfg.max_fibers; ++i) {
        if (vm->fibers[i].state == SAGE_FIBER_DEAD || vm->fibers[i].state == SAGE_FIBER_FINISHED) {
            ScriptFiber* f = &vm->fibers[i];
            memset(f, 0, sizeof(*f));
            f->id = vm->next_fiber_id++;
            if (f->id == 0u) f->id = vm->next_fiber_id++;
            f->state = SAGE_FIBER_READY;
            f->entry_fn_hash = h;
            f->ip = fn->entry_ip;
            return f->id;
        }
    }
    return 0u;
}

void sage_script_kill_fiber(SageScriptVm* vm, SageFiberId fiber_id) {
    if (!vm || fiber_id == 0u) return;
    for (uint32_t i = 0u; i < vm->cfg.max_fibers; ++i) {
        if (vm->fibers[i].id == fiber_id) {
            vm->fibers[i].state = SAGE_FIBER_DEAD;
            return;
        }
    }
}

SageFiberState sage_script_fiber_state(const SageScriptVm* vm, SageFiberId fiber_id) {
    if (!vm || fiber_id == 0u) return SAGE_FIBER_DEAD;
    for (uint32_t i = 0u; i < vm->cfg.max_fibers; ++i) {
        if (vm->fibers[i].id == fiber_id) return vm->fibers[i].state;
    }
    return SAGE_FIBER_DEAD;
}

void sage_script_post_event_hash(SageScriptVm* vm, uint64_t event_hash) {
    if (!vm || event_hash == 0u) return;
    for (uint32_t i = 0u; i < vm->cfg.max_fibers; ++i) {
        if (vm->fibers[i].state == SAGE_FIBER_WAIT_EVENT &&
            vm->fibers[i].wait_event_hash == event_hash) {
            vm->fibers[i].state = SAGE_FIBER_READY;
            vm->fibers[i].wait_event_hash = 0u;
        }
    }
}

void sage_script_post_event(SageScriptVm* vm, const char* event_name) {
    if (!vm || !event_name) return;
    sage_script_post_event_hash(vm, sage_script_hash_name(event_name));
}

void sage_script_tick(SageScriptVm* vm, float dt_seconds) {
    if (!vm || !vm->prog) return;
    uint32_t active = 0u, finished = 0u;
    for (uint32_t i = 0u; i < vm->cfg.max_fibers; ++i) {
        ScriptFiber* f = &vm->fibers[i];
        if (f->state == SAGE_FIBER_WAIT_TIME) {
            f->wait_timer_s -= dt_seconds;
            if (f->wait_timer_s <= 0.0f) {
                f->wait_timer_s = 0.0f;
                f->state = SAGE_FIBER_READY;
            }
        }
        if (f->state == SAGE_FIBER_READY) {
            exec_fiber(vm, f);
        }
        if (f->state == SAGE_FIBER_READY ||
            f->state == SAGE_FIBER_WAIT_TIME ||
            f->state == SAGE_FIBER_WAIT_EVENT) {
            active++;
        } else if (f->state == SAGE_FIBER_FINISHED) {
            finished++;
        }
    }
    vm->stats.active_fibers = active;
    vm->stats.finished_fibers = finished;
    vm->stats.total_globals = vm->global_count;
}

SageResult sage_script_set_global_num(SageScriptVm* vm, const char* name, double value) {
    if (!vm || !name) return SAGE_ERR_ARGUMENT;
    ScriptGlobalEntry* g = ensure_global_slot(vm, name);
    if (!g) return SAGE_ERR_NOMEM;
    g->value = sage_script_num(value);
    vm->stats.total_globals = vm->global_count;
    return SAGE_OK;
}

SageResult sage_script_get_global_num(const SageScriptVm* vm, const char* name, double* out_value) {
    if (!vm || !name || !out_value) return SAGE_ERR_ARGUMENT;
    uint64_t h = sage_script_hash_name(name);
    for (uint32_t i = 0u; i < vm->global_count; ++i) {
        if (vm->globals[i].name_hash == h && vm->globals[i].value.type == SAGE_SCRIPT_VAL_NUMBER) {
            *out_value = vm->globals[i].value.number;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

SageResult sage_script_set_global_str(SageScriptVm* vm, const char* name, const char* value) {
    if (!vm || !name || !value) return SAGE_ERR_ARGUMENT;
    ScriptGlobalEntry* g = ensure_global_slot(vm, name);
    if (!g) return SAGE_ERR_NOMEM;
    g->value.type = SAGE_SCRIPT_VAL_STRING;
    g->value.number = 0.0;
    memset(g->value.str, 0, sizeof(g->value.str));
    copy_str_safe(g->value.str, sizeof(g->value.str), value);
    vm->stats.total_globals = vm->global_count;
    return SAGE_OK;
}

SageResult sage_script_get_global_str(const SageScriptVm* vm, const char* name, const char** out_value) {
    if (!vm || !name || !out_value) return SAGE_ERR_ARGUMENT;
    uint64_t h = sage_script_hash_name(name);
    for (uint32_t i = 0u; i < vm->global_count; ++i) {
        if (vm->globals[i].name_hash == h && vm->globals[i].value.type == SAGE_SCRIPT_VAL_STRING) {
            *out_value = vm->globals[i].value.str;
            return SAGE_OK;
        }
    }
    return SAGE_ERR_NOT_FOUND;
}

uint32_t sage_script_global_count(const SageScriptVm* vm) {
    return vm ? vm->global_count : 0u;
}

SageResult sage_script_global_at(const SageScriptVm* vm,
                                 uint32_t index,
                                 const char** out_name,
                                 SageScriptValue* out_value) {
    if (!vm || index >= vm->global_count) return SAGE_ERR_ARGUMENT;
    if (out_name) *out_name = vm->globals[index].name;
    if (out_value) *out_value = vm->globals[index].value;
    return SAGE_OK;
}

const char* sage_script_last_error(const SageScriptVm* vm) {
    return (vm && vm->last_error[0]) ? vm->last_error : "";
}

void sage_script_get_stats(const SageScriptVm* vm, SageScriptStats* out_stats) {
    if (!vm || !out_stats) return;
    *out_stats = vm->stats;
}

/* =========================================================================
 * S5 deterministic tick snapshots (globals + fibers; program/natives are
 * host-owned and must match on restore).
 * =========================================================================*/
#define SAGE_SCRIPT_SNAP_MAGIC "SAGESCR1"
#define SAGE_SCRIPT_SNAP_VERSION 1u

SageResult sage_script_snapshot(const SageScriptVm* vm,
                                const SageAllocator* allocator,
                                uint8_t** out_bytes, size_t* out_size) {
    size_t total;
    uint8_t* buf;
    size_t off = 0u;
    uint32_t version = SAGE_SCRIPT_SNAP_VERSION;

    if (!vm || !out_bytes || !out_size) return SAGE_ERR_ARGUMENT;
    *out_bytes = NULL;
    *out_size = 0u;
    total = 8u + 4u + 4u +
            sizeof(ScriptGlobalEntry) * SAGE_SCRIPT_MAX_GLOBALS +
            sizeof(ScriptFiber) * SAGE_SCRIPT_MAX_FIBERS +
            4u + sizeof(SageScriptConfig) + sizeof(SageScriptStats) + 192u;
    buf = (uint8_t*)sage_alloc(allocator, total);
    if (!buf) return SAGE_ERR_NOMEM;

    memcpy(buf + off, SAGE_SCRIPT_SNAP_MAGIC, 8u); off += 8u;
    memcpy(buf + off, &version, 4u); off += 4u;
    memcpy(buf + off, &vm->global_count, 4u); off += 4u;
    memcpy(buf + off, vm->globals, sizeof(ScriptGlobalEntry) * SAGE_SCRIPT_MAX_GLOBALS);
    off += sizeof(ScriptGlobalEntry) * SAGE_SCRIPT_MAX_GLOBALS;
    memcpy(buf + off, vm->fibers, sizeof(ScriptFiber) * SAGE_SCRIPT_MAX_FIBERS);
    off += sizeof(ScriptFiber) * SAGE_SCRIPT_MAX_FIBERS;
    memcpy(buf + off, &vm->next_fiber_id, 4u); off += 4u;
    memcpy(buf + off, &vm->cfg, sizeof(SageScriptConfig)); off += sizeof(SageScriptConfig);
    memcpy(buf + off, &vm->stats, sizeof(SageScriptStats)); off += sizeof(SageScriptStats);
    memcpy(buf + off, vm->last_error, 192u); off += 192u;

    *out_bytes = buf;
    *out_size = off;
    return SAGE_OK;
}

SageResult sage_script_restore(SageScriptVm* vm, const uint8_t* bytes, size_t size) {
    size_t off = 0u;
    uint32_t version = 0u;
    uint32_t global_count = 0u;
    size_t expected;

    if (!vm || !bytes) return SAGE_ERR_ARGUMENT;
    expected = 8u + 4u + 4u +
               sizeof(ScriptGlobalEntry) * SAGE_SCRIPT_MAX_GLOBALS +
               sizeof(ScriptFiber) * SAGE_SCRIPT_MAX_FIBERS +
               4u + sizeof(SageScriptConfig) + sizeof(SageScriptStats) + 192u;
    if (size != expected || memcmp(bytes, SAGE_SCRIPT_SNAP_MAGIC, 8u) != 0)
        return SAGE_ERR_ARGUMENT;
    off = 8u;
    memcpy(&version, bytes + off, 4u); off += 4u;
    if (version != SAGE_SCRIPT_SNAP_VERSION) return SAGE_ERR_ARGUMENT;
    memcpy(&global_count, bytes + off, 4u); off += 4u;
    if (global_count > SAGE_SCRIPT_MAX_GLOBALS) return SAGE_ERR_ARGUMENT;
    vm->global_count = global_count;
    memcpy(vm->globals, bytes + off, sizeof(ScriptGlobalEntry) * SAGE_SCRIPT_MAX_GLOBALS);
    off += sizeof(ScriptGlobalEntry) * SAGE_SCRIPT_MAX_GLOBALS;
    memcpy(vm->fibers, bytes + off, sizeof(ScriptFiber) * SAGE_SCRIPT_MAX_FIBERS);
    off += sizeof(ScriptFiber) * SAGE_SCRIPT_MAX_FIBERS;
    memcpy(&vm->next_fiber_id, bytes + off, 4u); off += 4u;
    memcpy(&vm->cfg, bytes + off, sizeof(SageScriptConfig)); off += sizeof(SageScriptConfig);
    memcpy(&vm->stats, bytes + off, sizeof(SageScriptStats)); off += sizeof(SageScriptStats);
    memcpy(vm->last_error, bytes + off, 192u);
    return SAGE_OK;
}
