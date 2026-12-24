CC     ?= cc
AR     ?= ar
CFLAGS ?= -O2 -fPIC
INC     = -Iwren/include -Iwren/vm -Iwren/optional
SRC     = mwren_shim.c $(wildcard wren/vm/*.c) $(wildcard wren/optional/*.c)
OBJ     = $(patsubst %.c,out/%.o,$(notdir $(SRC)))
VPATH   = . wren/vm wren/optional

out/libmwren_native.a: $(OBJ)
	$(AR) rcs $@ $^

out/%.o: %.c | out
	$(CC) -std=c99 $(CFLAGS) $(INC) -c $< -o $@

out:
	mkdir -p out

# AddressSanitizer + garbage collection on every allocation
check: | out
	$(CC) -std=c99 -g -fsanitize=address -DWREN_DEBUG_GC_STRESS=1 $(INC) test/shim_test.c $(SRC) -lm -o out/shim_test
	./out/shim_test

.PHONY: check clean

clean:
	rm -rf out
