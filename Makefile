# lab5 Makefile（在 lab4 基线上升级：写时复制 COW fork、物理页引用计数、exec 参数栈装配）
CC   = riscv64-unknown-elf-gcc
LD   = riscv64-unknown-elf-ld
OBJCOPY ?= riscv64-unknown-elf-objcopy
NM   ?= riscv64-unknown-elf-nm
CFLAGS = -Wall -Werror -O -std=gnu99 -mcmodel=medany -ffreestanding \
         -nostdlib -fno-common -ggdb -march=rv64gc -fno-stack-protector -fno-pie
QEMU = qemu-system-riscv64
CPUS ?= 1

UFLAGS = -Wall -Werror -O -std=gnu99 -mcmodel=medany -ffreestanding \
         -nostdlib -fno-common -ggdb -march=rv64gc \
         -fno-stack-protector -fno-pie -I. -DSID=2024302111073

UPROGS = sh hi spin badecall bufstorm badaccess memcap dump memtest alt schedtest
UPROGS += bench lottery_test stride_test
UPROGS += zerocopy cowpair echo cowtest
UPROGS += fsstress cat crashtest fstest

OBJS = \
  kernel/entry.o \
  kernel/start.o \
  kernel/console.o \
  kernel/printf.o \
  kernel/main.o \
  kernel/spinlock.o \
  kernel/string.o \
  kernel/kalloc.o \
  kernel/vm.o \
  kernel/proc.o \
  kernel/swtch.o \
  kernel/trampoline.o \
  kernel/trap.o \
  kernel/kernelvec.o \
  kernel/plic.o \
  kernel/syscall.o \
  kernel/sysproc.o \
  kernel/sysfile.o \
  kernel/sleeplock.o \
  kernel/bio.o \
  kernel/log.o \
  kernel/fs.o \
  kernel/file.o \
  kernel/virtio_disk.o \
  kernel/crash.o

kernel/kernel: $(OBJS) kernel/kernel.ld
	$(LD) -T kernel/kernel.ld -o $@ $(OBJS)

%.o: %.c kernel/riscv.h kernel/course_sid.h kernel/defs.h kernel/proc.h kernel/vm.h kernel/ulayout.h
	$(CC) $(CFLAGS) -Ikernel -c -o $@ $<

%.o: %.S
	$(CC) $(CFLAGS) -Ikernel -c -o $@ $<

# usys 桩由 perl 脚本生成(课程赠送,勿改)
user/usys.S: user/usys.pl
	perl user/usys.pl > user/usys.S

# 用户公共对象只构建一次，避免多程序并行构建时互相覆盖（-j 竞态）。
user-flat:
	mkdir -p user-flat

user-flat/ulib.o: user/ulib.c user/user.h kernel/types.h kernel/riscv.h kernel/vm.h | user-flat
	$(CC) $(UFLAGS) -Iuser -c user/ulib.c -o $@

user-flat/printf.o: user/printf.c user/user.h kernel/types.h | user-flat
	$(CC) $(UFLAGS) -Iuser -c user/printf.c -o $@

user-flat/usys.o: user/usys.S user/user.h kernel/types.h | user-flat
	$(CC) $(UFLAGS) -Iuser -c user/usys.S -o $@

# 用户程序 → 链接(基址 0)→ 平铺二进制
# lab3 使用派生链接脚本 user_paged.ld：在 .data 前插入 4KB 对齐，
# 使“只读代码段”与“可写数据段”落在不同物理页，页粒度权限才能隔离。
user-flat/%.bin: user/%.c user/user.h user/user_paged.ld \
                 user-flat/ulib.o user-flat/printf.o user-flat/usys.o | user-flat
	$(CC) $(UFLAGS) -Iuser -c $< -o user-flat/$*.o
	@EXTRA_OBJS=; \
	if [ -f user/common.c ]; then \
	  $(CC) $(UFLAGS) -Iuser -c user/common.c -o user-flat/common.o; \
	  EXTRA_OBJS=user-flat/common.o; \
	fi; \
	$(LD) -T user/user_paged.ld -o user-flat/$*.elf \
	    user-flat/$*.o $$EXTRA_OBJS user-flat/ulib.o user-flat/printf.o user-flat/usys.o
	$(OBJCOPY) -O binary user-flat/$*.elf $@

# 内嵌程序表（lab3 扩展 ABI）：
#   每项 = .quad start; .quad bin_end; .quad data_start; .quad mem_end;
#          .asciz "name"; .balign 8
#   以四个 .quad 0 结尾。start/bin_end 给出平铺二进制范围；
#   data_start 用于区分 r-xu 代码页与 rw-u 数据页；
#   mem_end 是链接脚本 end 符号，覆盖 .bss（objcopy 不输出 NOBITS 的尾部）。
kernel/userimg.S: Makefile $(addprefix user-flat/,$(UPROGS:=.bin))
	printf '.section .rodata\n .global _uprog_table\n_uprog_table:\n' > $@.tmp
	for p in $(UPROGS); do \
	  dstart=`$(NM) user-flat/$$p.elf | awk '$$3=="_data_start"{print $$1}'`; \
	  mend=`$(NM) user-flat/$$p.elf | awk '$$3=="end"{print $$1}'`; \
	  printf ' .quad _uprog_%s_start\n .quad _uprog_%s_end\n .quad 0x%s\n .quad 0x%s\n .asciz "%s"\n .balign 8\n' \
	    $$p $$p "$$dstart" "$$mend" $$p >> $@.tmp; \
	  printf ' .global _uprog_%s_start\n_uprog_%s_start:\n .incbin "user-flat/%s.bin"\n .global _uprog_%s_end\n_uprog_%s_end:\n .balign 8\n' \
	    $$p $$p $$p $$p $$p >> $@.tmp; \
	done
	printf ' .quad 0\n .quad 0\n .quad 0\n .quad 0\n' >> $@.tmp
	mv $@.tmp $@

clean-extra:
	rm -rf user-flat kernel/userimg.S kernel/userimg.S.tmp user/usys.S user/_* mkfs/mkfs fs.img

HOSTCC ?= cc

QEMUOPTS_FS = -global virtio-mmio.force-legacy=false \
              -drive file=fs.img,if=none,format=raw,id=x0 \
              -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
QEMU += $(QEMUOPTS_FS)

.PRECIOUS: user-flat/%.bin

user/_%: user-flat/%.bin
	$(OBJCOPY) -S user-flat/$*.elf $@

mkfs/mkfs: mkfs/mkfs.c kernel/fs.h kernel/param.h kernel/types.h kernel/stat.h kernel/course_sid.h
	mkdir -p mkfs
	$(HOSTCC) -Wall -Werror -I. -o mkfs/mkfs mkfs/mkfs.c

fs.img: mkfs/mkfs $(patsubst %,user/_%,$(UPROGS))
	./mkfs/mkfs fs.img $(patsubst %,user/_%,$(UPROGS))

fsimg: fs.img

qemu: fs.img

# 验收环境固定(排雷环节禁止改动本行以下内容)
qemu: kernel/kernel
	$(QEMU) -machine virt -bios none -kernel kernel/kernel -m 128M -smp $(CPUS) -nographic

clean:
	rm -rf kernel/*.o kernel/kernel user-flat kernel/userimg.S kernel/userimg.S.tmp user/usys.S user/_* mkfs/mkfs fs.img
