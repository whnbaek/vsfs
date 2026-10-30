# Flavour comes from BUILD's suffix: <dir>-memcheck (for valgrind's memcheck, with
# undefined-behaviour checks compiled into traps so that no sanitizer runtime is needed), <dir>-tsan
# (TSan), anything else plain.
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
# $(PMOD_DIR)/<name>.c to $(OBJ)/pmod/<name>.o. The provided part of the inode and fs layers lives
# in inode_provided.c and fs_provided.c, the inode layer's allocator included.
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
LAYER_RULE_inode := inode.c may call only the functions of inode.h and vdisk.h
LAYER_RULE_fs    := fs.c may call only fs.h and the inode_* functions of inode.h, never the disk
# The disk calls a layer may not make although the disk library is linked into its unit test.
LAYER_DISK_fs    := vdisk_read vdisk_write vdisk_nblocks
FAKE_OBJS        := $(foreach n,$(MOD_NAMES),$(FAKE_BELOW_$(n)))

# `all` builds BINS (shipped programs) and UNIT_BINS, `unit` UNIT_BINS only.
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
# stdio diagnostics on stdout and stderr, and, in inode.c only, the three student-facing vdisk
# calls (vdisk_nblocks, vdisk_read, vdisk_write). The gate looks at the undefined symbols of the
# module objects and, for constructs that leave none, at the module sources (comments included),
# at their preprocessed text and at the compiled instructions, which no spelling of the source
# changes. A banned call is banned under every name the C library exports for it: an undefined
# symbol and the banned names are compared with the decorations of the library's aliases (leading
# underscores, _IO_ and __libc_; the suffixes _nocancel, _chk, _2 and 64) stripped.
# The calls that open a host file as a stream (fopen, fdopen, freopen, tmpfile) are banned, so
# stdio (dprintf included) reaches the host only through the descriptors the process already has;
# the calls that write to, duplicate or close a descriptor outside stdio are banned as well (a
# closed stderr would silence a checker). The module may not end a thread, look up symbols at run
# time or reach another process, and its source may not opt out of the checkers' instrumentation,
# which an inlined block copy or fill escapes. Ending the process is not banned, nor is writing
# to stdout or stderr; the staff read every submission for a faked pass. A module may not detect
# that it runs under a test or a checker, nor make a lock call that a test's wrapper does not see:
# the names a test's link adds (__wrap_, __real_), the C library's aliases of the lock calls
# (__pthread_) and the checkers' run-time names are banned, and the preprocessed source may not
# depend on the checker. No module code runs outside the calls made to it: a student object has no
# constructor, destructor or indirect function, and defines no global name that starts with an
# underscore (the implementation's: start-up code and checkers call some) or that the C library
# defines (the whole program, the parent of the phases included, would call it in the library's
# place). The module may not call the layers linked around it
# either: an undefined symbol with a prefix in BANNED_PREFIXES is banned unless a module object
# gives it a strong global definition, which makes it the module's own function or variable. Only
# the student's objects are checked. Inside the module, an undefined symbol of a student object
# that another module object defines must be defined by SAME or FAKE_BELOW of the first, or the
# first object's unit test cannot link. A student object may not define a global symbol that the
# provided module code defines: some provided definitions are weak, and a student's own would
# silently take their place.
BANNED_PREFIXES := fs_ fsctl_ app_ fsck_ fake_ stamp_ __wrap_ __real_ __pthread_ __interceptor_ \
  __sanitizer_ __tsan_ __asan_ __lsan_ __ubsan_ __msan_ Annotate WTFAnnotate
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
  sigsuspend sigtimedwait sigqueue sem_open mtx_init mtx_lock mtx_unlock mtx_destroy cnd_init \
  cnd_wait cnd_signal cnd_broadcast cnd_destroy call_once pthread_once remove unlinkat rmdir \
  truncate pthread_sigmask sigprocmask timer_create killpg renameat renameat2 link linkat symlink \
  symlinkat access faccessat eaccess euidaccess chmod fchmod fchmodat chown fchown lchown fchownat \
  __fxstatat __fxstatat64 __xstat64 __lxstat64 __fxstat64 utime utimes futimes lutimes futimens \
  utimensat mkdtemp mkfifo mkfifoat __xmknod __xmknodat readlink readlinkat chdir fchdir chroot \
  sigwaitinfo epoll_pwait eventfd eventfd_read pthread_sigqueue gsignal ssignal sigset sysv_signal \
  bsd_signal __sysv_signal sighold sigrelse sigignore sigpause __sigpause __xpg_sigpause \
  siginterrupt ualarm daemon execl execle execlp execvpe fexecve program_invocation_name \
  program_invocation_short_name __progname __progname_full getauxval \
  _IO_file_fopen _IO_file_open _IO_file_attach _IO_file_write _IO_file_xsputn _IO_file_close \
  _IO_file_close_it _IO_do_write _IO_proc_open llseek open_by_handle_at name_to_handle_at \
  mkostemps mkdirat statx statfs statvfs fstatfs fstatvfs scandir scandirat fdopendir readdir \
  readdir_r getdirentries nftw ftw fts_open fts64_open glob realpath canonicalize_file_name \
  posix_openpt catopen updwtmp updwtmpx utmpname lchmod futimesat fallocate posix_fallocate \
  mount umount umount2 __nss_files_fopen rexec rexec_af sigblock sigsetmask siggetmask sigvec \
  sigstack sigaltstack signalfd semop semtimedop semget msgrcv msgsnd msgget shmget shmat \
  epoll_create epoll_create1 epoll_ctl timerfd_create timerfd_settime inotify_init inotify_init1 \
  fanotify_init socketpair pipe pipe2 syslog vsyslog openlog close fclose fcloseall \
  dl_iterate_phdr _dl_addr _dl_argv __libc_stack_end prctl arch_prctl pthread_getname_np environ \
  register_printf_function register_printf_specifier register_printf_modifier register_printf_type
# Strips the decorations under which the C library exports the same function again.
ALIAS_NORM := s/^(_IO_|__libc_|_+)//; s/(_nocancel|_chk|_2)$$//; s/64$$//
BANNED_SOURCE := _Atomic|stdatomic\.h|__atomic_|__sync_|(^|[^A-Za-z0-9_])_*asm_*[[:space:]]*(volatile|goto|inline|__volatile__|\(|$$)|_mm_pause|__builtin_ia32_|__pause|immintrin\.h|emmintrin\.h|xmmintrin\.h|x86intrin\.h|ia32intrin\.h|no_sanitize|Annotate[[:upper:]]|__tsan_|__SANITIZE_THREAD__|__builtin_(mem|str|stp|bzero|bcopy)
# BANNED_SOURCE for the preprocessed text, which no line splice, token paste or #line hides. It
# leaves out assembly, which the C library's headers use to name functions, and the compiled
# instructions stand in for it. Of the __atomic_ names it bans the compiler's atomic builtins
# and the atomics library's calls, since the C library's headers declare types of that prefix.
BANNED_PP := _Atomic|stdatomic\.h|__atomic_(load|store|exchange|compare_exchange|add_fetch|sub_fetch|and_fetch|xor_fetch|or_fetch|nand_fetch|fetch_|test_and_set|clear|thread_fence|signal_fence|always_lock_free|is_lock_free)|__sync_|_mm_pause|__builtin_ia32_|__pause|immintrin\.h|emmintrin\.h|xmmintrin\.h|x86intrin\.h|ia32intrin\.h|no_sanitize|Annotate[[:upper:]]|__tsan_|__builtin_(mem|str|stp|bzero|bcopy)
PP_FLAGS := $(filter-out -MMD -MP,$(CPPFLAGS)) -std=c11 -pthread -Wno-builtin-macro-redefined -D__DATE__='"Jan  1 1970"' -D__TIME__='"00:00:00"'
# Instructions that compiled C code without atomics or assembly never contains: atomic
# read-modify-writes and fences, the spin-wait hint, transactions, system calls, time stamps.
BANNED_INSNS := lock|xchg[a-z]*[[:space:]].*\(|cmpxchg|xadd|[lms]fence|pause|xbegin|xend|xabort|xtest|syscall|sysenter|int[[:space:]]|rdtsc|cpuid

check-symbols:
	@bad=0; \
	mkdir -p "$(OBJ)/check" || exit 2; \
	for f in $(MOD_NAMES:%=$(SRC_DIR)/%.c); do \
	  if grep -nE '$(BANNED_SOURCE)' "$$f" >/dev/null; then \
	    echo "banned construct in $$f (atomics, inline assembly, CPU pause intrinsics, inlined block copies and sanitizer opt-outs are not allowed, comments included):"; \
	    grep -noE '$(BANNED_SOURCE)' "$$f" | sed 's/^/banned source: line /'; bad=1; \
	  fi; \
	  pp="$(OBJ)/check/$$(basename "$$f" .c)"; \
	  $(CC) $(PP_FLAGS) -E -o "$$pp.i" "$$f" && $(CC) $(PP_FLAGS) -fsanitize=thread -E -o "$$pp.tsan.i" "$$f" || exit 2; \
	  hits=$$(grep -oE '$(BANNED_PP)' "$$pp.i" | sort -u | tr '\n' ' '); \
	  if [ -n "$$hits" ]; then echo "banned construct in $$f once preprocessed: $$hits"; bad=1; fi; \
	  if [ "$$(cksum < "$$pp.i")" != "$$(cksum < "$$pp.tsan.i")" ]; then \
	    echo "banned construct in $$f: its preprocessed text differs under ThreadSanitizer"; bad=1; \
	  fi; \
	done; \
	$(MAKE) --no-print-directory $(MODULE_OBJS) $(FAKE_OBJS) >&2 || exit 2; \
	for o in $(MOD_OBJS); do \
	  n=$$(basename $$o .o).c; \
	  for i in $$(objdump -d --no-show-raw-insn "$$o" | awk -F '\t' '$$1 ~ /^ *[0-9a-f]+:$$/ { print $$2 }' | \
	              grep -E '^($(BANNED_INSNS))' | awk '{ print $$1 }' | sort -u); do \
	    echo "banned instruction: $$i ($$n)"; bad=1; \
	  done; \
	  for s in $$(readelf -SW "$$o" | sed -n 's/^ *\[ *[0-9]*\] \([^ ]*\) .*/\1/p'); do \
	    case "$$s" in .init|.fini|.init_array*|.fini_array*|.preinit_array*|.ctors*|.dtors*) \
	      echo "banned section: $$s ($$n: code that runs when the program starts or ends)"; bad=1;; esac; \
	  done; \
	  for s in $$(nm "$$o" | awk '$$2 == "i" { print $$3 }'); do \
	    echo "banned definition: $$s ($$n: an indirect function, resolved when the program starts)"; bad=1; \
	  done; \
	done; \
	clib=" $$(nm -D --defined-only $$($(CC) -print-file-name=libc.so.6) $$($(CC) -print-file-name=libpthread.so.0) | \
	          awk 'NF == 3 { sub(/@.*/, "", $$3); print $$3 }' | tr '\n' ' ') "; \
	[ "$$clib" != "  " ] || { echo "cannot list the names the C library defines" >&2; exit 2; }; \
	for o in $(MOD_OBJS); do \
	  for s in $$(nm -g --defined-only "$$o" | awk 'NF == 3 { print $$3 }'); do \
	    case "$$s" in _*|Annotate*|WTFAnnotate*) \
	      echo "banned definition: $$s ($$(basename $$o .o).c: a global name may not start with an underscore or name a checker's hook)"; bad=1; continue;; esac; \
	    case "$$clib" in *" $$s "*) \
	      echo "banned definition: $$s ($$(basename $$o .o).c: the C library defines it, and the whole program would call this one instead; make it static or rename it)"; bad=1;; esac; \
	  done; \
	done; \
	nbanned=" $$(printf '%s\n' $(BANNED_SYMBOLS) | sed -E '$(ALIAS_NORM)' | tr '\n' ' ') "; \
	own=" $$(nm -g --defined-only $(MOD_OBJS) | awk 'NF == 3 && $$2 ~ /^[BCDGRST]$$/ { print $$3 }' | tr '\n' ' ') "; \
	for o in $(MOD_OBJS); do \
	  for s in $$(nm -u "$$o" | awk '{print $$NF}'); do \
	    n=$$(printf '%s\n' "$$s" | sed -E '$(ALIAS_NORM)'); \
	    case "$$nbanned" in *" $$n "*) echo "banned symbol: $$s ($$(basename $$o .o).c)"; bad=1;; esac; \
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
	  n=$$1; linked=$$2; rule=$$3; disk=" $$4 "; \
	  allowed=" $$(nm -g --defined-only $$linked | awk 'NF == 3 { print $$3 }' | tr '\n' ' ') "; \
	  for s in $$(nm -u "$(OBJ)/mod/$$n.o" | awk '{print $$NF}'); do \
	    case "$$disk" in *" $$s "*) \
	      echo "layer violation: $$n.c calls $$s ($$rule)"; bad=1; continue;; esac; \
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
	$(foreach n,$(MOD_NAMES),layer $(n) '$(SAME_$(n)) $(FAKE_BELOW_$(n))' '$(LAYER_RULE_$(n))' '$(LAYER_DISK_$(n))';) \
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

# The fs layer is tested over the fake inode layer, never over inode.o or inode_provided.o. Its
# test wraps pthread_mutex_unlock and pthread_rwlock_unlock to run a call right after another call
# releases a lock.
$(BUILD)/test_fs: $(OBJ)/harness/tests/test_fs.o $(OBJ)/mod/fs.o $(SAME_fs) $(FAKE_BELOW_fs) $(LIB_OBJS)
	$(CC) $(LDFLAGS) -Wl,--wrap=pthread_mutex_unlock -Wl,--wrap=pthread_rwlock_unlock -o $@ $^

# Block copies and the module's copies, fills and string functions must stay real library calls:
# an inlined one is invisible to TSan.
$(OBJ)/harness/disk/vdisk.o $(MODULE_OBJS): CFLAGS += -fno-builtin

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
