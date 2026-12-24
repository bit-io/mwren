#define _POSIX_C_SOURCE 199309L
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wren.h"
#include "wren_vm.h"

#define MW_MAX_METHODS 512
#define MW_MAX_CLASSES 64
#define MW_MAX_DEPTH 32

enum { EV_WRITE = 1, EV_ERROR, EV_LOAD, EV_BIND_METHOD, EV_CALL, EV_ALLOC, EV_FINALIZE, EV_BIND_CLASS };
enum { T_NULL = 0, T_BOOL, T_NUM, T_STRING, T_LIST, T_MAP, T_FOREIGN, T_OTHER, T_HANDLE, T_SAME };
enum { ST_OK = 0, ST_COMPILE, ST_RUNTIME, ST_BUSY, ST_MISSING };

typedef int32_t (*mw_cb)(int32_t, int32_t, int32_t, const char*, const char*, const char*, void*);

typedef struct mw_value {
    int type;
    double num;
    char* str;
    struct mw_value** items; /* list: elements; map: k0, v0, k1, v1, ... */
    int count, cap;
} mw_value;

typedef struct {
    WrenVM* vm;
    mw_cb cb;
    void* env;
    int busy;
    WrenHandle** handles;
    int nhandles;
    mw_value* result;   /* result of the last get / call        */
    int result_handle;  /* handle of that result if T_OTHER     */
    char* source;       /* module source provided by the host   */
    char* error;        /* abort message set by the host        */
    mw_value* ret;      /* return value of the current foreign call */
    mw_value** args;    /* arguments of the current foreign call    */
    int argc;
    int32_t self_id;
    int32_t new_id;
    int kind;           /* event of the running host call, 0 outside  */
    int* temps;         /* handles that live until the return is written */
    int ntemps;
    uint64_t time_limit_ns;
} mw_ctx;

typedef struct { mw_ctx* ctx; int32_t class_id; int32_t obj_id; } mw_foreign;

static char* dup_str(const char* s) {
    size_t n = strlen(s ? s : "") + 1;
    char* d = (char*)malloc(n);
    if (d) memcpy(d, s ? s : "", n);
    return d;
}

/* ---- values ---------------------------------------------------------- */

mw_value* mw_val_new(int32_t type) {
    mw_value* v = (mw_value*)calloc(1, sizeof(mw_value));
    v->type = type;
    return v;
}
void mw_val_free(mw_value* v) {
    if (!v) return;
    for (int i = 0; i < v->count; i++) mw_val_free(v->items[i]);
    free(v->items);
    free(v->str);
    free(v);
}
void mw_val_set_num(mw_value* v, double d) { v->num = d; }
void mw_val_set_int(mw_value* v, int64_t i) { v->num = (double)i; }
void mw_val_set_str(mw_value* v, const char* s) { free(v->str); v->str = dup_str(s); }
void mw_val_push(mw_value* v, mw_value* child) {
    if (v->count == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = (mw_value**)realloc(v->items, sizeof(mw_value*) * v->cap);
    }
    v->items[v->count++] = child;
}
int32_t mw_val_type(const mw_value* v) { return v ? v->type : T_NULL; }
double mw_val_num(const mw_value* v) { return v->num; }
/* saturates instead of the undefined behaviour of casting NaN / huge doubles */
int64_t mw_val_int(const mw_value* v) {
    double d = v->num;
    if (d != d) return 0;
    if (d >= 9223372036854775807.0) return INT64_MAX;
    if (d <= -9223372036854775808.0) return INT64_MIN;
    return (int64_t)d;
}
int32_t mw_val_is_int(const mw_value* v) {
    double d = v->num;
    return d >= -9007199254740992.0 && d <= 9007199254740992.0 && d == (double)(int64_t)d;
}
const char* mw_val_str(const mw_value* v) { return v->str ? v->str : ""; }
int32_t mw_val_len(const mw_value* v) { return v->count; }
mw_value* mw_val_at(const mw_value* v, int32_t i) { return (i >= 0 && i < v->count) ? v->items[i] : NULL; }

/* Wren -> host. Reads the VM's objects directly: no slots, no allocation in the VM. */
static mw_value* from_wren(Value value, int depth) {
    mw_value* v = mw_val_new(T_NULL);
    if (IS_NULL(value) || IS_UNDEFINED(value)) return v;
    if (IS_BOOL(value)) { v->type = T_BOOL; v->num = AS_BOOL(value) ? 1 : 0; }
    else if (IS_NUM(value)) { v->type = T_NUM; v->num = AS_NUM(value); }
    else if (IS_STRING(value)) { v->type = T_STRING; v->str = dup_str(AS_CSTRING(value)); }
    else if (IS_FOREIGN(value)) {
        mw_foreign* f = (mw_foreign*)AS_FOREIGN(value)->data;
        v->type = T_FOREIGN;
        v->num = f->obj_id;
    } else if (depth < MW_MAX_DEPTH && IS_LIST(value)) {
        ObjList* list = AS_LIST(value);
        v->type = T_LIST;
        for (int i = 0; i < list->elements.count; i++)
            mw_val_push(v, from_wren(list->elements.data[i], depth + 1));
    } else if (depth < MW_MAX_DEPTH && IS_MAP(value)) {
        ObjMap* map = AS_MAP(value);
        v->type = T_MAP;
        for (uint32_t i = 0; i < map->capacity; i++) {
            if (IS_UNDEFINED(map->entries[i].key)) continue;
            mw_val_push(v, from_wren(map->entries[i].key, depth + 1));
            mw_val_push(v, from_wren(map->entries[i].value, depth + 1));
        }
    } else {
        v->type = T_OTHER;
    }
    return v;
}

/* host -> Wren. Uses slots above `slot` as scratch space. */
static void to_wren(WrenVM* vm, const mw_value* v, int slot, int depth) {
    wrenEnsureSlots(vm, slot + 3);
    int type = v ? v->type : T_NULL;
    switch (type) {
    case T_BOOL: wrenSetSlotBool(vm, slot, v->num != 0); break;
    case T_NUM: wrenSetSlotDouble(vm, slot, v->num); break;
    case T_STRING: wrenSetSlotString(vm, slot, mw_val_str(v)); break;
    case T_LIST:
        if (depth >= MW_MAX_DEPTH) { wrenSetSlotNull(vm, slot); break; }
        wrenSetSlotNewList(vm, slot);
        for (int i = 0; i < v->count; i++) {
            to_wren(vm, v->items[i], slot + 1, depth + 1);
            wrenInsertInList(vm, slot, -1, slot + 1);
        }
        break;
    case T_MAP:
        if (depth >= MW_MAX_DEPTH) { wrenSetSlotNull(vm, slot); break; }
        wrenSetSlotNewMap(vm, slot);
        for (int i = 0; i + 1 < v->count; i += 2) {
            int kt = v->items[i]->type;
            if (kt != T_NULL && kt != T_BOOL && kt != T_NUM && kt != T_STRING) continue;
            to_wren(vm, v->items[i], slot + 1, depth + 1);
            to_wren(vm, v->items[i + 1], slot + 2, depth + 1);
            wrenSetMapValue(vm, slot, slot + 1, slot + 2);
        }
        break;
    case T_HANDLE: { /* an object the host holds a reference to */
        mw_ctx* c = (mw_ctx*)wrenGetUserData(vm);
        int h = (int)v->num;
        if (h >= 0 && h < c->nhandles && c->handles[h]) wrenSetSlotHandle(vm, slot, c->handles[h]);
        else wrenSetSlotNull(vm, slot);
        break;
    }
    default: wrenSetSlotNull(vm, slot); break;
    }
}

/* ---- callbacks ------------------------------------------------------- */

static int32_t emit(mw_ctx* c, int kind, int n, int m, const char* a, const char* b, const char* s) {
    return c->cb(kind, n, m, a ? a : "", b ? b : "", s ? s : "", c->env);
}

static void abort_fiber(WrenVM* vm, int slot, const char* message) {
    wrenEnsureSlots(vm, slot + 1);
    wrenSetSlotString(vm, slot, message);
    wrenAbortFiber(vm, slot);
}

/* Shared by methods and constructors: collect arguments, run the host, report errors. */
static int32_t host_invoke(WrenVM* vm, int kind, int id) {
    mw_ctx* c = (mw_ctx*)wrenGetUserData(vm);
    int slots = wrenGetSlotCount(vm);
    c->argc = slots - 1;
    c->args = (mw_value**)calloc(slots ? slots : 1, sizeof(mw_value*));
    for (int i = 0; i < c->argc; i++) c->args[i] = from_wren(vm->apiStack[i + 1], 0);
    c->self_id = -1;
    if (kind == EV_CALL && IS_FOREIGN(vm->apiStack[0]))
        c->self_id = ((mw_foreign*)AS_FOREIGN(vm->apiStack[0])->data)->obj_id;
    c->new_id = -1;
    c->kind = kind;
    int32_t rc = emit(c, kind, id, 0, "", "", "");
    c->kind = 0;
    for (int i = 0; i < c->argc; i++) mw_val_free(c->args[i]);
    free(c->args);
    c->args = NULL;
    c->argc = 0;
    return rc;
}

void mw_release(mw_ctx* c, int32_t h);

static void call_method(WrenVM* vm, int id) {
    mw_ctx* c = (mw_ctx*)wrenGetUserData(vm);
    int32_t rc = host_invoke(vm, EV_CALL, id);
    if (rc != 0) abort_fiber(vm, 0, c->error ? c->error : "host function failed");
    else to_wren(vm, c->ret, 0, 0);
    for (int i = 0; i < c->ntemps; i++) mw_release(c, c->temps[i]);
    c->ntemps = 0;
    mw_val_free(c->ret);
    c->ret = NULL;
    free(c->error);
    c->error = NULL;
}

static void allocate_object(WrenVM* vm, int class_id) {
    mw_ctx* c = (mw_ctx*)wrenGetUserData(vm);
    int32_t rc = host_invoke(vm, EV_ALLOC, class_id);
    int argc = wrenGetSlotCount(vm);
    if (rc != 0) {
        abort_fiber(vm, argc, c->error ? c->error : "host constructor failed");
    } else {
        mw_foreign* f = (mw_foreign*)wrenSetSlotNewForeign(vm, 0, 0, sizeof(mw_foreign));
        f->ctx = c;
        f->class_id = class_id;
        f->obj_id = c->new_id;
    }
    free(c->error);
    c->error = NULL;
}

static void finalize_object(void* data) {
    mw_foreign* f = (mw_foreign*)data;
    emit(f->ctx, EV_FINALIZE, f->class_id, f->obj_id, "", "", "");
}

static void allocate_unbound(WrenVM* vm) {
    abort_fiber(vm, wrenGetSlotCount(vm), "foreign class is not registered by the host");
}

/* one distinct C function per bound method / class (octal digits) */
#define R8(X, p) X(p##0) X(p##1) X(p##2) X(p##3) X(p##4) X(p##5) X(p##6) X(p##7)
#define R64(X, p) R8(X, p##0) R8(X, p##1) R8(X, p##2) R8(X, p##3) R8(X, p##4) R8(X, p##5) R8(X, p##6) R8(X, p##7)
#define R512(X) R64(X, 00) R64(X, 01) R64(X, 02) R64(X, 03) R64(X, 04) R64(X, 05) R64(X, 06) R64(X, 07)

#define DEF_M(n) static void method_##n(WrenVM* vm) { call_method(vm, n); }
R512(DEF_M)
#define DEF_C(n) static void class_##n(WrenVM* vm) { allocate_object(vm, n); }
R64(DEF_C, 0)

#define REF_M(n) method_##n,
static const WrenForeignMethodFn METHODS[MW_MAX_METHODS] = { R512(REF_M) };
#define REF_C(n) class_##n,
static const WrenForeignMethodFn CLASSES[MW_MAX_CLASSES] = { R64(REF_C, 0) };

static void on_write(WrenVM* vm, const char* text) {
    emit((mw_ctx*)wrenGetUserData(vm), EV_WRITE, 0, 0, text, "", "");
}
static void on_error(WrenVM* vm, WrenErrorType type, const char* module, int line, const char* message) {
    emit((mw_ctx*)wrenGetUserData(vm), EV_ERROR, (int)type, line, module, message, "");
}
static void load_done(WrenVM* vm, const char* name, struct WrenLoadModuleResult result) {
    (void)vm; (void)name;
    free((void*)result.source);
}
static WrenLoadModuleResult on_load(WrenVM* vm, const char* name) {
    mw_ctx* c = (mw_ctx*)wrenGetUserData(vm);
    WrenLoadModuleResult result;
    memset(&result, 0, sizeof(result));
    if (emit(c, EV_LOAD, 0, 0, name, "", "") == 0 && c->source) {
        result.source = c->source; /* ownership moves to load_done */
        result.onComplete = load_done;
        c->source = NULL;
    }
    return result;
}
static WrenForeignMethodFn on_bind_method(WrenVM* vm, const char* module, const char* cls,
                                          bool is_static, const char* signature) {
    int32_t id = emit((mw_ctx*)wrenGetUserData(vm), EV_BIND_METHOD, is_static, 0, module, cls, signature);
    return (id >= 0 && id < MW_MAX_METHODS) ? METHODS[id] : NULL;
}
static WrenForeignClassMethods on_bind_class(WrenVM* vm, const char* module, const char* cls) {
    WrenForeignClassMethods m;
    memset(&m, 0, sizeof(m));
    int32_t id = emit((mw_ctx*)wrenGetUserData(vm), EV_BIND_CLASS, 0, 0, module, cls, "");
    if (id >= 0 && id < MW_MAX_CLASSES) {
        m.allocate = CLASSES[id];
        m.finalize = finalize_object;
    } else if (strcmp(module, "random") != 0) { /* keep Wren's own Random */
        m.allocate = allocate_unbound;
    }
    return m;
}

/* ---- host side of a foreign call ------------------------------------- */

int32_t mw_arg_count(mw_ctx* c) { return c->argc; }
mw_value* mw_arg(mw_ctx* c, int32_t i) { return (i >= 0 && i < c->argc) ? c->args[i] : NULL; }
int32_t mw_self_id(mw_ctx* c) { return c->self_id; }
void mw_set_new_id(mw_ctx* c, int32_t id) { c->new_id = id; }
void mw_set_error(mw_ctx* c, const char* s) { free(c->error); c->error = dup_str(s); }
void mw_set_source(mw_ctx* c, const char* s) { free(c->source); c->source = dup_str(s); }

/* ---- VM -------------------------------------------------------------- */

mw_ctx* mw_new(mw_cb cb, void* env, int64_t initial_heap, int64_t min_heap, int32_t growth) {
    mw_ctx* c = (mw_ctx*)calloc(1, sizeof(mw_ctx));
    c->cb = cb;
    c->env = env;
    c->result_handle = -1;
    WrenConfiguration config;
    wrenInitConfiguration(&config);
    config.writeFn = on_write;
    config.errorFn = on_error;
    config.loadModuleFn = on_load;
    config.bindForeignMethodFn = on_bind_method;
    config.bindForeignClassFn = on_bind_class;
    config.userData = c;
    if (initial_heap > 0) config.initialHeapSize = (size_t)initial_heap;
    if (min_heap > 0) config.minHeapSize = (size_t)min_heap;
    if (growth > 0) config.heapGrowthPercent = growth;
    c->vm = wrenNewVM(&config);
    return c;
}

/* returns 0, or 1 when called from inside a callback (the VM cannot free itself) */
int32_t mw_free(mw_ctx* c) {
    if (c->busy) return 1;
    for (int i = 0; i < c->nhandles; i++)
        if (c->handles[i]) wrenReleaseHandle(c->vm, c->handles[i]);
    c->busy = 1;
    wrenFreeVM(c->vm); /* runs the remaining finalizers */
    free(c->handles);
    free(c->temps);
    mw_val_free(c->result);
    free(c->source);
    free(c);
    return 0;
}

int32_t mw_busy(mw_ctx* c) { return c->busy; }
int64_t mw_bytes(mw_ctx* c) { return (int64_t)c->vm->bytesAllocated; }
void mw_gc(mw_ctx* c) { if (!c->busy) { c->busy = 1; wrenCollectGarbage(c->vm); c->busy = 0; } }

/* 0 switches a limit off; steps and time are counted per exec / call */
void mw_set_limits(mw_ctx* c, int64_t steps, int64_t ms, int64_t bytes) {
    c->vm->mwStepLimit = steps > 0 ? (uint64_t)steps : 0;
    c->time_limit_ns = ms > 0 ? (uint64_t)ms * 1000000u : 0;
    c->vm->mwMemLimit = bytes > 0 ? (size_t)bytes : 0;
}
int32_t mw_limit_hit(mw_ctx* c) { return c->vm->mwLimitHit; }

static void arm_limits(mw_ctx* c) {
    c->vm->mwSteps = 0;
    c->vm->mwLimitHit = 0;
    c->vm->mwDeadlineNs = 0;
    if (c->time_limit_ns) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        c->vm->mwDeadlineNs = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec + c->time_limit_ns;
    }
}

int32_t mw_interpret(mw_ctx* c, const char* module, const char* source) {
    if (c->busy) return ST_BUSY;
    arm_limits(c);
    c->busy = 1;
    WrenInterpretResult r = wrenInterpret(c->vm, module, source);
    c->busy = 0;
    return r == WREN_RESULT_SUCCESS ? ST_OK : (r == WREN_RESULT_COMPILE_ERROR ? ST_COMPILE : ST_RUNTIME);
}

int32_t mw_has_variable(mw_ctx* c, const char* module, const char* name) {
    if (c->busy) return 0;
    wrenEnsureSlots(c->vm, 1);
    return wrenHasModule(c->vm, module) && wrenHasVariable(c->vm, module, name);
}

static int32_t keep(mw_ctx* c, WrenHandle* h) {
    for (int i = 0; i < c->nhandles; i++)
        if (!c->handles[i]) { c->handles[i] = h; return i; }
    c->handles = (WrenHandle**)realloc(c->handles, sizeof(WrenHandle*) * (c->nhandles + 1));
    c->handles[c->nhandles] = h;
    return c->nhandles++;
}

static void set_result(mw_ctx* c) { /* from slot 0 */
    mw_val_free(c->result);
    c->result = from_wren(c->vm->apiStack[0], 0);
    c->result_handle = -1;
    if (c->result->type == T_OTHER || c->result->type == T_FOREIGN) c->result_handle = keep(c, wrenGetSlotHandle(c->vm, 0));
}

int32_t mw_get_variable(mw_ctx* c, const char* module, const char* name) {
    if (c->busy) return ST_BUSY;
    if (!mw_has_variable(c, module, name)) return ST_MISSING;
    wrenEnsureSlots(c->vm, 1);
    wrenGetVariable(c->vm, module, name, 0);
    set_result(c);
    return ST_OK;
}

int32_t mw_variable_handle(mw_ctx* c, const char* module, const char* name) {
    if (!mw_has_variable(c, module, name)) return -1;
    wrenEnsureSlots(c->vm, 1);
    wrenGetVariable(c->vm, module, name, 0);
    return keep(c, wrenGetSlotHandle(c->vm, 0));
}

/* Ref to an argument of the running host call (-1: the receiver). Returns a handle or -1. */
int32_t mw_arg_handle(mw_ctx* c, int32_t i) {
    if (!c->kind || i < -1 || i >= c->argc || (i < 0 && c->kind != EV_CALL)) return -1;
    Value v = c->vm->apiStack[i + 1];
    if (!IS_OBJ(v) || IS_STRING(v)) return -1;
    return keep(c, wrenMakeHandle(c->vm, v));
}

/* T_SAME means "the very object I was given": resolve it while the slots are intact */
static void resolve_same(mw_ctx* c, mw_value* v) {
    if (v->type == T_SAME) {
        int h = mw_arg_handle(c, (int)v->num);
        v->type = h < 0 ? T_NULL : T_HANDLE;
        v->num = h;
        if (h >= 0) {
            c->temps = (int*)realloc(c->temps, sizeof(int) * (c->ntemps + 1));
            c->temps[c->ntemps++] = h;
        }
    }
    for (int i = 0; i < v->count; i++) resolve_same(c, v->items[i]);
}
void mw_set_return(mw_ctx* c, mw_value* v) {
    resolve_same(c, v);
    mw_val_free(c->ret);
    c->ret = v;
}

mw_value* mw_result(mw_ctx* c) { return c->result; }
/* handle of the last result when it is an object (-1 otherwise); the caller owns it */
int32_t mw_result_handle(mw_ctx* c) { int h = c->result_handle; c->result_handle = -1; return h; }

void mw_release(mw_ctx* c, int32_t h) {
    /* allowed inside callbacks: releasing a handle never runs the GC */
    if (h < 0 || h >= c->nhandles || !c->handles[h]) return;
    wrenReleaseHandle(c->vm, c->handles[h]);
    c->handles[h] = NULL;
}

/* receiver.signature(args...) ; `args` is a T_LIST value and is consumed */
int32_t mw_call(mw_ctx* c, int32_t receiver, const char* signature, mw_value* args) {
    int32_t status;
    if (c->busy) status = ST_BUSY;
    else if (receiver < 0 || receiver >= c->nhandles || !c->handles[receiver]) status = ST_MISSING;
    else if (args->count > 16) status = ST_MISSING;
    else {
        WrenHandle* method = wrenMakeCallHandle(c->vm, signature);
        int n = args->count;
        wrenEnsureSlots(c->vm, n + 1);
        wrenSetSlotHandle(c->vm, 0, c->handles[receiver]);
        for (int i = 0; i < n; i++) to_wren(c->vm, args->items[i], i + 1, 0);
        arm_limits(c);
        c->busy = 1;
        WrenInterpretResult r = wrenCall(c->vm, method);
        c->busy = 0;
        wrenReleaseHandle(c->vm, method);
        status = r == WREN_RESULT_SUCCESS ? ST_OK : ST_RUNTIME;
        if (status == ST_OK) set_result(c);
    }
    mw_val_free(args);
    return status;
}
