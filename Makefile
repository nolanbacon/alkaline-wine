# alkaline-wine: runs Windows console programs on AlkalineOS.
#
#   make            build/wine, to go in AlkalineOS's /bin (from 1.13 on)
#   make samples    a few Windows programs to try, with the mingw-w64 compiler

CC     := gcc
WINCC  := x86_64-w64-mingw32-gcc
CFLAGS := -m64 -std=gnu11 -O2 -ffreestanding -fno-builtin -fshort-wchar -fno-pie -fno-pic -fno-stack-protector \
          -fno-asynchronous-unwind-tables -fno-strict-aliasing -fno-tree-loop-distribute-patterns -mcmodel=small \
          -Wall -Wextra -MMD -MP
OBJS    := $(patsubst src/%,build/%.o,$(wildcard src/*.c src/*.S))
SAMPLES := $(patsubst samples/%.c,build/samples/%.exe,$(wildcard samples/*.c))

.PHONY: all samples clean
all: build/wine
samples: $(SAMPLES)

build/wine: $(OBJS) src/link.ld
	ld -m elf_x86_64 -T src/link.ld -nostdlib --build-id=none -z noexecstack -z max-page-size=0x1000 -s -o $@ $(OBJS)

build/%.o: src/%
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/samples/%.exe: samples/%.c
	@mkdir -p $(dir $@)
	$(WINCC) -O2 -Wall -s -o $@ $<

clean:
	rm -rf build

-include $(OBJS:.o=.d)
