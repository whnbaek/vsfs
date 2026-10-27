# Flavour comes from BUILD's suffix: <dir>-memcheck (for valgrind's memcheck, with undefined-behaviour
# checks compiled into traps so that no sanitizer runtime is needed), <dir>-tsan (TSan), anything else
# plain.
# SRC_DIR names the directory of the student's module sources (inode.c, fs.c), PMOD_DIR that of the
# provided module sources and headers. Both are vsfs/, where the two kinds sit side by side.
SRC_DIR  ?= vsfs
PMOD_DIR ?= vsfs
BUILD    ?= build

ifneq ($(filter %-memcheck,$(BUILD)),)
SAN := -fsanitize=undefined -fsanitize-undefined-trap-on-error -fno-omit-frame-pointer
OPT := -O1 -g
else ifneq ($(filter %-tsan,$(BUILD)),)
SAN := -fsanitize=thread
OPT := -O1 -g
else
SAN :=
OPT := -O2 -g
endif

OBJ      := $(BUILD)/obj
CPPFLAGS := -D_GNU_SOURCE -I$(PMOD_DIR) -I$(SRC_DIR) -Ivsfs -Iharness/disk -Iharness/kernel -Iharness/tools -MMD -MP
CFLAGS   := -std=c11 -pthread -Wall -Wextra $(OPT) $(SAN)
LDFLAGS  := -pthread $(SAN)

# The disk, linked into every program.
LIB_OBJS := $(OBJ)/harness/disk/vdisk.o

# The checker library behind vsfs-fsck, also linked into the applications.
CHECK_OBJS := $(OBJ)/harness/tools/fsck.o

# The kernel layer around the module: syscalls.h for the applications, fsctl.h for the test frame.
VFS_OBJS := $(OBJ)/harness/kernel/kernel.o

# Application library, linked into every application: the parent (flow.o), the phase frame (app.o).
APP_OBJS := $(OBJ)/harness/apps/flow.o $(OBJ)/harness/apps/app.o $(OBJ)/harness/apps/stamp.o

# Module objects: the student's $(SRC_DIR)/<name>.c compiles to $(OBJ)/mod/<name>.o, the provided
# $(PMOD_DIR)/<name>.c to $(OBJ)/pmod/<name>.o. The provided part of the inode and fs layers lives in
# inode_provided.c and fs_provided.c, the inode layer's allocator included.
MOD_NAMES   := inode fs
MOD_OBJS     = $(MOD_NAMES:%=$(OBJ)/mod/%.o)
PMOD_OBJS    = $(OBJ)/pmod/inode_provided.o $(OBJ)/pmod/fs_provided.o
MODULE_OBJS  = $(MOD_OBJS) $(PMOD_OBJS)

# The unit test of a layer links the student's file of that layer and the provided file of the same
# layer over the fake of the layer below, so a student file may reach the rest of the module only
# through the functions those two define.
SAME_inode       := $(OBJ)/pmod/inode_provided.o
SAME_fs          := $(OBJ)/pmod/fs_provided.o
FAKE_BELOW_inode := $(OBJ)/harness/tests/fakes/fake_alloc.o
FAKE_BELOW_fs    := $(OBJ)/harness/tests/fakes/fake_inode.o
LAYER_RULE_inode := inode.c may call only the functions of inode.h
LAYER_RULE_fs    := fs.c may call only the functions of fs.h and the inode_* functions of inode.h
FAKE_OBJS        := $(foreach n,$(MOD_NAMES),$(FAKE_BELOW_$(n)))

# `all` builds BINS (shipped programs), `unit` UNIT_BINS.
APPS       := seqtest pagedb fsx createrace progress
BINS       := $(BUILD)/vsfs-fsck $(BUILD)/vsfs-dump $(APPS:%=$(BUILD)/%)
UNIT_BINS  := $(BUILD)/test_inode $(BUILD)/test_fs

.PHONY: all memcheck tsan unit test check-symbols clean

all: $(BINS) $(UNIT_BINS)
unit: $(UNIT_BINS)
test:
	./grade.py

memcheck:
	$(MAKE) --no-print-directory BUILD=$(BUILD)-memcheck all
tsan:
	$(MAKE) --no-print-directory BUILD=$(BUILD)-tsan all

# Student code may use only mutexes, condition variables, rwlocks, libc memory/string functions,
# stdio diagnostics on stdout and stderr, and the three student-facing vdisk calls (vdisk_nblocks,
# vdisk_read, vdisk_write). The gate looks at the undefined symbols of the module objects and, for
# constructs that leave none, at the module sources (comments included). The calls that open a host
# file as a stream (fopen, fdopen, freopen, tmpfile) are banned, so stdio (dprintf included) reaches
# the host only through the descriptors the process already has; the calls that write to or
# duplicate a descriptor outside stdio are banned as well. The module may not end a thread, look up
# symbols at run time or reach another process, and its source may not opt out of the checkers'
# instrumentation. Ending the process is not banned; it fails the test it happens in. The module
# may not call the layers linked around it either: an undefined symbol with a prefix in
# BANNED_PREFIXES is banned unless a module object gives it a strong global definition, which
# makes it the module's own function or variable. Only the student's objects are checked. Inside the
# module, an undefined symbol of a student object that another module object defines must be defined
# by SAME or FAKE_BELOW of the first, or the first object's unit test cannot link. A student object
# may not define a global symbol that the provided module code defines: some provided definitions
# are weak, and a student's own would silently take their place.
BANNED_PREFIXES := fs_ fsctl_ app_ fsck_
BANNED_SYMBOLS := open openat creat read write pread pwrite pread64 pwrite64 lseek mmap munmap \
  fopen fread fdopen socket connect fork vfork execve execv execvp system popen sleep usleep \
  nanosleep sched_yield pthread_create pthread_kill pthread_spin_lock pthread_spin_trylock \
  pthread_barrier_wait pthread_cond_timedwait sem_init sem_wait sem_trywait sem_timedwait sem_post \
  signal sigaction raise kill vdisk_set_latency_us vdisk_get_stats vdisk_gate_arm \
  vdisk_gate_wait_stalled vdisk_gate_release vdisk_create vdisk_load vdisk_save vdisk_close \
  open64 openat64 creat64 fopen64 freopen freopen64 mmap64 lseek64 syscall clone thrd_create \
  clock_nanosleep select pselect poll ppoll epoll_wait pause sigwait alarm setitimer \
  pthread_mutex_timedlock pthread_rwlock_timedrdlock pthread_rwlock_timedwrlock \
  pthread_cond_clockwait pthread_yield pthread_spin_init pthread_mutex_trylock \
  pthread_rwlock_tryrdlock pthread_rwlock_trywrlock ftruncate unlink rename mkdir opendir fsync \
  stat __xstat __fxstat __lxstat dup dup2 dlopen __open_2 __open64_2 __openat_2 __read_chk \
  __pread_chk __pread64_chk __fread_chk \
  tmpfile tmpfile64 mkstemp mkstemp64 mkostemp mkostemp64 mkstemps pwritev preadv readv writev \
  sendfile copy_file_range shm_open memfd_create \
  dup3 __dup2 fcntl fcntl64 __fcntl __libc_fcntl64 \
  __write __write_nocancel __libc_pwrite __pwrite64 pwritev2 pwritev64 pwritev64v2 preadv2 \
  preadv64 preadv64v2 vmsplice splice tee eventfd_write send sendto sendmsg sendmmsg __send \
  pthread_exit pthread_cancel thrd_exit pthread_kill_other_threads_np \
  dlsym dlvsym dlmopen __libc_dlsym __libc_dlvsym ptrace process_vm_writev process_vm_readv \
  thrd_sleep thrd_yield mtx_trylock mtx_timedlock cnd_timedwait posix_spawn posix_spawnp \
  sigsuspend sigtimedwait sigqueue sem_open
BANNED_SOURCE := _Atomic|stdatomic\.h|__atomic_|__sync_|(^|[^A-Za-z0-9])_*asm_*([^A-Za-z0-9]|$$)|_mm_pause|__builtin_ia32_pause|immintrin\.h|emmintrin\.h|xmmintrin\.h|no_sanitize|Annotate[[:upper:]]|__tsan_|__SANITIZE_THREAD__

check-symbols:
	@bad=0; \
	for f in $(MOD_NAMES:%=$(SRC_DIR)/%.c); do \
	  if grep -nE '$(BANNED_SOURCE)' "$$f" >/dev/null; then \
	    echo "banned construct in $$f (atomics, inline assembly and sanitizer opt-outs are not allowed, comments included):"; \
	    grep -nE '$(BANNED_SOURCE)' "$$f" | sed 's/^/banned source: /'; bad=1; \
	  fi; \
	done; \
	$(MAKE) --no-print-directory $(MODULE_OBJS) $(FAKE_OBJS) >&2 || exit 2; \
	own=" $$(nm -g --defined-only $(MOD_OBJS) | awk 'NF == 3 && $$2 ~ /^[BCDGRST]$$/ { print $$3 }' | tr '\n' ' ') "; \
	for o in $(MOD_OBJS); do \
	  for s in $$(nm -u "$$o" | awk '{print $$NF}'); do \
	    for b in $(BANNED_SYMBOLS); do \
	      if [ "$$s" = "$$b" ]; then echo "banned symbol: $$s ($$(basename $$o .o).c)"; bad=1; fi; \
	    done; \
	    for p in $(BANNED_PREFIXES); do \
	      case "$$s" in "$$p"*) case "$$own" in *" $$s "*) ;; \
	        *) echo "banned symbol: $$s ($$(basename $$o .o).c)"; bad=1;; esac;; esac; \
	    done; \
	  done; \
	done; \
	provided=" $$(nm -g --defined-only $(PMOD_OBJS) | awk 'NF == 3 { print $$3 }' | tr '\n' ' ') "; \
	for o in $(MOD_OBJS); do \
	  for s in $$(nm -g --defined-only "$$o" | awk 'NF == 3 { print $$3 }'); do \
	    case "$$provided" in *" $$s "*) \
	      echo "redefinition: $$(basename $$o .o).c defines $$s, which the provided code defines"; bad=1;; esac; \
	  done; \
	done; \
	layer() { \
	  n=$$1; linked=$$2; rule=$$3; \
	  allowed=" $$(nm -g --defined-only $$linked | awk 'NF == 3 { print $$3 }' | tr '\n' ' ') "; \
	  for s in $$(nm -u "$(OBJ)/mod/$$n.o" | awk '{print $$NF}'); do \
	    case "$$allowed" in *" $$s "*) continue;; esac; \
	    for o in $(MODULE_OBJS); do \
	      [ "$$o" != "$(OBJ)/mod/$$n.o" ] || continue; \
	      t=$$(nm -g --defined-only "$$o" | awk -v s="$$s" 'NF == 3 && $$3 == s { print $$2; exit }'); \
	      [ -n "$$t" ] || continue; \
	      case "$$t" in [TtWwi]) how=calls;; *) how=uses;; esac; \
	      echo "layer violation: $$n.c $$how $$s of $$(basename $$o .o).c ($$rule; each unit test links one layer alone over a fake of the layer below)"; \
	      bad=1; \
	    done; \
	  done; \
	}; \
	$(foreach n,$(MOD_NAMES),layer $(n) '$(SAME_$(n)) $(FAKE_BELOW_$(n))' '$(LAYER_RULE_$(n))';) \
	exit $$bad

# fsck and dump read the raw format and never link module code.
$(BUILD)/vsfs-fsck: $(OBJ)/harness/tools/vsfs_fsck.o $(CHECK_OBJS) $(LIB_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD)/vsfs-dump: $(OBJ)/harness/tools/vsfs_dump.o $(LIB_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

# An application links the whole file system (the kernel layer, the module, the disk)
# and the checker.
$(APPS:%=$(BUILD)/%): $(BUILD)/%: $(OBJ)/harness/apps/%.o $(APP_OBJS) $(VFS_OBJS) $(CHECK_OBJS) \
                                  $(MODULE_OBJS) $(LIB_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

# The inode layer is tested over the fake allocator, never over the real one.
$(BUILD)/test_inode: $(OBJ)/harness/tests/test_inode.o $(OBJ)/mod/inode.o $(SAME_inode) $(FAKE_BELOW_inode) \
                     $(LIB_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

# The fs layer is tested over the fake inode layer, never over inode.o or inode_provided.o.
$(BUILD)/test_fs: $(OBJ)/harness/tests/test_fs.o $(OBJ)/mod/fs.o $(SAME_fs) $(FAKE_BELOW_fs) $(LIB_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

# Block copies and the module's copies and fills must stay real library calls: an inlined one is
# invisible to TSan.
$(OBJ)/harness/disk/vdisk.o $(MODULE_OBJS): CFLAGS += -fno-builtin-memcpy -fno-builtin-memmove \
                                             -fno-builtin-memset

$(OBJ)/mod/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(OBJ)/pmod/%.o: $(PMOD_DIR)/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(OBJ)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf build build-* logs .cache

-include $(wildcard $(OBJ)/*/*.d $(OBJ)/*/*/*.d $(OBJ)/*/*/*/*.d)
