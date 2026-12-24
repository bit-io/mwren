#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef struct mw_ctx mw_ctx;
typedef struct mw_value mw_value;
typedef int32_t (*mw_cb)(int32_t, int32_t, int32_t, const char*, const char*, const char*, void*);
mw_ctx* mw_new(mw_cb, void*, int64_t, int64_t, int32_t);
int32_t mw_free(mw_ctx*), mw_interpret(mw_ctx*, const char*, const char*);
int32_t mw_get_variable(mw_ctx*, const char*, const char*), mw_variable_handle(mw_ctx*, const char*, const char*);
int32_t mw_result_handle(mw_ctx*), mw_call(mw_ctx*, int32_t, const char*, mw_value*);
int32_t mw_arg_handle(mw_ctx*, int32_t), mw_limit_hit(mw_ctx*);
void mw_release(mw_ctx*, int32_t), mw_set_limits(mw_ctx*, int64_t, int64_t, int64_t);
void mw_set_new_id(mw_ctx*, int32_t), mw_set_return(mw_ctx*, mw_value*), mw_set_source(mw_ctx*, const char*);
mw_value* mw_val_new(int32_t);
void mw_val_push(mw_value*, mw_value*), mw_val_set_int(mw_value*, int64_t), mw_val_set_str(mw_value*, const char*);

static mw_ctx* vm;
static int kept = -1, finalized = 0;

static mw_value* val(int type, int64_t i) { mw_value* v = mw_val_new(type); mw_val_set_int(v, i); return v; }

static int32_t host(int32_t ev, int32_t n, int32_t m, const char* a, const char* b, const char* c, void* env) {
    (void)n; (void)m; (void)a; (void)b; (void)c; (void)env;
    switch (ev) {
    case 3: mw_set_source(vm, "class M { static x { 1 } }"); return 0;
    case 4: return 0;                  /* every foreign method is method 0 */
    case 5: {                          /* returns [arg0, "s", {same this}] */
        if (kept < 0) kept = mw_arg_handle(vm, 0);
        mw_value* list = mw_val_new(4);
        mw_val_push(list, val(9, 0));
        mw_value* s = mw_val_new(3);
        mw_val_set_str(s, "s");
        mw_val_push(list, s);
        mw_val_push(list, val(9, -1));
        mw_set_return(vm, list);
        return 0;
    }
    case 6: mw_set_new_id(vm, 1); return 0;
    case 7: finalized++; return 0;
    case 8: return 0;
    default: return 0;
    }
}

int main(void) {
    vm = mw_new(host, NULL, 65536, 65536, 20);
    assert(mw_interpret(vm, "main",
        "foreign class F {\n construct new() {}\n foreign go(a)\n}\n"
        "for (i in 0...50) F.new().go([i, {\"k\": \"v\" * 10}])\n"
        "var twice = Fn.new {|x| x }\nimport \"m\" for M") == 0);
    assert(kept >= 0);

    int fn = mw_variable_handle(vm, "main", "twice");
    mw_value* map = mw_val_new(5);
    mw_value* key = mw_val_new(3);
    mw_val_set_str(key, "a");
    mw_val_push(map, key);
    mw_value* nested = mw_val_new(4);
    mw_val_push(nested, val(8, kept));
    mw_val_push(map, nested);
    mw_value* args = mw_val_new(4);
    mw_val_push(args, map);
    assert(mw_call(vm, fn, "call(_)", args) == 0);
    mw_release(vm, fn);
    mw_release(vm, kept);

    assert(mw_interpret(vm, "main", "var = ") == 1);
    assert(mw_interpret(vm, "main", "Fiber.abort(\"x\")") == 2);

    mw_set_limits(vm, 5000, 0, 0);
    assert(mw_interpret(vm, "main", "while (true) {}") == 2 && mw_limit_hit(vm) == 1);
    mw_set_limits(vm, 0, 50, 0);
    assert(mw_interpret(vm, "main", "while (true) {}") == 2 && mw_limit_hit(vm) == 2);
    mw_set_limits(vm, 0, 0, 1000000);
    assert(mw_interpret(vm, "main", "var k = []\nwhile (true) k.add(\"x\" * 5000)") == 2 && mw_limit_hit(vm) == 3);

    assert(mw_free(vm) == 0);
    assert(finalized == 50);
    puts("shim_test: OK");
    return 0;
}
