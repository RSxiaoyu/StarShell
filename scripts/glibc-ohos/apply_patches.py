#!/usr/bin/env python3
"""Apply StarShell/OHOS patches to a glibc 2.39 / 2.43 source tree.

1) dl-map-segments: file-backed PROT_EXEC mappings are denied in the app sandbox, so
   executable segments are mapped anonymously, filled via pread64, icache-flushed,
   then mprotected with JIT enabled (prctl 0x6a6974, open-only: the elfloader
   never disables it, mirroring native/c-runtime/elfloader/elfloader.c).
2) clone3: sandbox seccomp kills clone3 with SIGSYS, so always use the clone fallback.
3) rseq: skip registration (the rseq syscall may also be trapped).
4) dl-load: _dl_ohos_open_sidecar() resolves .starshell_sym sidecars.
"""
import pathlib
import re
import shutil
import sys

MARK = "OHOS_PATCHED"

HELPER = "\n".join([
    "/* OHOS_PATCHED: executable segments are copied into anonymous memory because",
    "   file-backed PROT_EXEC mappings are denied in the HarmonyOS app sandbox. */",
    "static __always_inline ElfW(Addr)",
    "_dl_ohos_map_exec (const struct loadcmd *c, ElfW(Addr) addr, size_t length,",
    "                   int fd, int fixed)",
    "{",
    "  int flags = MAP_PRIVATE | MAP_ANONYMOUS | (fixed ? MAP_FIXED : 0);",
    "  void *map = __mmap ((void *) addr, length, (c->prot & ~PROT_EXEC) | PROT_WRITE,",
    "                      flags, -1, 0);",
    "  if (__glibc_unlikely (map == MAP_FAILED))",
    "    return (ElfW(Addr)) map;",
    "  size_t left = length;",
    "  ElfW(Off) off = c->mapoff;",
    "  char *cursor = (char *) map;",
    "  while (left > 0)",
    "    {",
    "      long int n = INTERNAL_SYSCALL_CALL (pread64, fd, cursor, left, off);",
    "      if (INTERNAL_SYSCALL_ERROR_P (n) || n <= 0)",
    "        break;",
    "      cursor += n;",
    "      off += n;",
    "      left -= (size_t) n;",
    "    }",
    "#ifdef __aarch64__",
    "  {",
    "    uintptr_t p = (uintptr_t) map & ~63UL;",
    "    uintptr_t end = (uintptr_t) map + length;",
    "    for (; p < end; p += 64)",
    "      __asm__ volatile (\"dc cvau, %0\" :: \"r\" (p) : \"memory\");",
    "    __asm__ volatile (\"dsb ish\" ::: \"memory\");",
    "    for (p = (uintptr_t) map & ~63UL; p < end; p += 64)",
    "      __asm__ volatile (\"ic ivau, %0\" :: \"r\" (p) : \"memory\");",
    "    __asm__ volatile (\"dsb ish\\n\\tisb\" ::: \"memory\");",
    "  }",
    "#endif",
    "  /* OHOS_PATCHED: JIT is enabled once by the elfloader (PR_SET_JIT, see",
    "     native/c-runtime/elfloader/elfloader.c) and never disabled: toggling it",
    "     off races concurrent JIT threads (e.g. V8 BaselineBatchCompiler).",
    "     Re-enabling is idempotent, so only the open half remains here. */",
    "  INTERNAL_SYSCALL_CALL (prctl, 0x6a6974L, 0, 0, 0, 0);",
    "  int rc = __mprotect (map, length, c->prot);",
    "  if (__glibc_unlikely (rc < 0))",
    "    {",
    "      __munmap (map, length);",
    "      return (ElfW(Addr)) MAP_FAILED;",
    "    }",
    "  return (ElfW(Addr)) map;",
    "}",
    "",
    "/* OHOS_PATCHED: remap one segment at a fixed address. */",
    "static __always_inline int",
    "_dl_ohos_map_fixed_segment (const struct loadcmd *c, ElfW(Addr) addr,",
    "                             size_t length, int fd)",
    "{",
    "  if ((c->prot & PROT_EXEC) != 0)",
    "    return _dl_ohos_map_exec (c, addr, length, fd, 1) == (ElfW(Addr)) MAP_FAILED",
    "           ? -1 : 0;",
    "  return __mmap ((void *) addr, length, c->prot,",
    "                 MAP_FIXED|MAP_COPY|MAP_FILE, fd, c->mapoff) == MAP_FAILED",
    "         ? -1 : 0;",
    "}",
    "",
])

FIRST_MMAP = re.compile(
    r"if \(__glibc_likely \(c->mapalign <= GLRO\(dl_pagesize\)\)\)\s*"
    r"return \(ElfW\(Addr\)\) __mmap \(\(void \*\) mappref, maplength, c->prot,\s*"
    r"MAP_COPY\|MAP_FILE, fd, c->mapoff\);")
FIRST_MMAP_NEW = "\n".join([
    "if ((c->prot & PROT_EXEC) != 0)",
    "    return _dl_ohos_map_exec (c, mappref, maplength, fd, 0);",
    "  if (__glibc_likely (c->mapalign <= GLRO(dl_pagesize)))",
    "    return (ElfW(Addr)) __mmap ((void *) mappref, maplength, c->prot,",
    "                                MAP_COPY|MAP_FILE, fd, c->mapoff);",
])

ALIGNED_MMAP = re.compile(
    r"map_start_aligned = \(ElfW\(Addr\)\) __mmap \(\(void \*\) map_start_aligned,\s*"
    r"maplength, c->prot,\s*MAP_COPY\|MAP_FILE\|MAP_FIXED,\s*fd, c->mapoff\);")
ALIGNED_MMAP_NEW = "\n".join([
    "if ((c->prot & PROT_EXEC) != 0)",
    "    map_start_aligned = _dl_ohos_map_exec (c, map_start_aligned, maplength, fd, 1);",
    "  else",
    "    map_start_aligned = (ElfW(Addr)) __mmap ((void *) map_start_aligned,",
    "                                             maplength, c->prot,",
    "                                             MAP_COPY|MAP_FILE|MAP_FIXED,",
    "                                             fd, c->mapoff);",
])

LOOP_MMAP = re.compile(
    r"&& \(__mmap \(\(void \*\) \(l->l_addr \+ c->mapstart\),\s*"
    r"c->mapend - c->mapstart, c->prot,\s*"
    r"MAP_FIXED\|MAP_COPY\|MAP_FILE,\s*fd, c->mapoff\)\s*== MAP_FAILED\)")
LOOP_MMAP_NEW = ("&& (_dl_ohos_map_fixed_segment (c, l->l_addr + c->mapstart,\n"
                 "                                  c->mapend - c->mapstart, fd) != 0)")

CLONE3_FN = re.compile(
    r"int\n__clone3_internal \(struct clone_args \*cl_args, int \(\*func\) \(void \*args\),\n"
    r"\s*void \*arg\)\n\{.*?\n\}\n", re.S)
CLONE3_FN_NEW = "\n".join([
    "int",
    "__clone3_internal (struct clone_args *cl_args, int (*func) (void *args),",
    "                   void *arg)",
    "{",
    "  /* OHOS_PATCHED: the sandbox seccomp filter kills clone3. */",
    "  (void) cl_args; (void) func; (void) arg;",
    "  __set_errno (ENOSYS);",
    "  return -1;",
    "}",
    "",
])

SPAWNI_BLOCK = re.compile(
    r"#ifdef HAVE_CLONE3_WRAPPER\n  args\.use_clone3 = true;\n"
    r"  new_pid = __clone3 \(&clone_args, sizeof \(clone_args\), __spawni_child,\n"
    r"\s*&args\);.*?\n#endif\n", re.S)
SPAWNI_BLOCK_NEW = "  /* OHOS_PATCHED: skip clone3 (sandbox SIGSYS). */\n  args.use_clone3 = false;\n"

OPEN_VERIFY_OPEN = re.compile(
    r"  if \(fd == -1\)\n"
    r"    /\* Open the file\.  We always open files read-only\.  \*/\n"
    r"    fd = __open64_nocancel \(name, O_RDONLY \| O_CLOEXEC\);")
OPEN_VERIFY_OPEN_NEW = "\n".join([
    "  if (fd == -1)",
    "    {",
    "      /* Open the file.  We always open files read-only.  */",
    "      fd = __open64_nocancel (name, O_RDONLY | O_CLOEXEC);",
    "      if (fd == -1)",
    "        /* OHOS_PATCHED: follow .starshell_sym sidecar symlinks. */",
    "        fd = _dl_ohos_open_sidecar (name);",
    "    }",
    "",
])

SIDECAR_HELPER = """
/* OHOS_PATCHED: the HarmonyOS app sandbox denies symlink(2); guest symlinks live in
   "<path>.starshell_sym" sidecars ("STARSHELL_SYM:<target>").  Follow them here so
   shared-object symlinks resolve during loading (8 hops, relative targets supported).
   Format mirrored in starshell_gate.c (SG_SYM_*) and fs_shim_internal.h: keep in sync. */
static int
_dl_ohos_open_sidecar (const char *name)
{
  char cur[PATH_MAX];
  if (name == NULL)
    return -1;
  size_t len = strlen (name);
  if (len == 0 || len >= sizeof (cur))
    return -1;
  memcpy (cur, name, len + 1);
  for (int hop = 0; hop < 8; ++hop)
    {
      static const char suffix[] = ".starshell_sym";
      char side[PATH_MAX + sizeof suffix];
      if (len + sizeof suffix > sizeof side)
        return -1;
      memcpy (side, cur, len);
      memcpy (side + len, suffix, sizeof suffix);
      int sfd = __open64_nocancel (side, O_RDONLY | O_CLOEXEC);
      if (sfd < 0)
        return -1;
      char buf[PATH_MAX + 32];
      ssize_t n = __read_nocancel (sfd, buf, sizeof (buf) - 1);
      __close_nocancel (sfd);
      static const char magic[] = "STARSHELL_SYM:";
      if (n <= (ssize_t) (sizeof (magic) - 1))
        {
          __set_errno (ENOENT);
          return -1;
        }
      buf[n] = '\\0';
      if (memcmp (buf, magic, sizeof (magic) - 1) != 0)
        {
          __set_errno (ENOENT);
          return -1;
        }
      const char *target = buf + sizeof (magic) - 1;
      if (target[0] == '/')
        {
          len = strlen (target);
          if (len >= sizeof (cur))
            {
              __set_errno (ENAMETOOLONG);
              return -1;
            }
          memcpy (cur, target, len + 1);
        }
      else
        {
          const char *slash = strrchr (cur, '/');
          size_t dlen = slash ? (size_t) (slash - cur) : 0;
          size_t tlen = strlen (target);
          if (dlen + 1 + tlen >= sizeof (cur))
            {
              __set_errno (ENAMETOOLONG);
              return -1;
            }
          cur[dlen] = '/';
          memcpy (cur + dlen + 1, target, tlen + 1);
          len = dlen + 1 + tlen;
        }
      int rfd = __open64_nocancel (cur, O_RDONLY | O_CLOEXEC);
      if (rfd >= 0)
        return rfd;
    }
  __set_errno (ENOENT);
  return -1;
}

"""



def patch(path, pattern, repl, what):
    text = pathlib.Path(path).read_text()
    if MARK in text:
        return
    text2, n = pattern.subn(repl, text, count=1)
    if n != 1:
        sys.exit("pattern not found: " + what)
    pathlib.Path(path).write_text(text2)


def main():
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".")
    p = root / "elf/dl-map-segments.h"
    text = p.read_text()
    if MARK not in text:
        text = text.replace("#include <dl-load.h>", "#include <dl-load.h>\n\n" + HELPER, 1)
        text = FIRST_MMAP.sub(lambda m: FIRST_MMAP_NEW, text, count=1)
        text = ALIGNED_MMAP.sub(lambda m: ALIGNED_MMAP_NEW, text, count=1)
        text = LOOP_MMAP.sub(lambda m: LOOP_MMAP_NEW, text, count=1)
        p.write_text(text)
    patch(root / "sysdeps/unix/sysv/linux/clone-internal.c", CLONE3_FN, lambda m: CLONE3_FN_NEW, "clone-internal")
    patch(root / "sysdeps/unix/sysv/linux/spawni.c", SPAWNI_BLOCK, lambda m: SPAWNI_BLOCK_NEW, "spawni")
    clone3_s = root / "sysdeps/unix/sysv/linux/aarch64/clone3.S"
    if clone3_s.exists():
        c3_text = clone3_s.read_text()
        if MARK not in c3_text:
            c3_text2, n = re.subn(r"\bsvc\s+0\b", "/* OHOS_PATCHED: disable clone3 */\n\tmov\tx0, #-ENOSYS", c3_text, count=1)
            if n == 1:
                clone3_s.write_text(c3_text2)
    dl_load = root / "elf/dl-load.c"
    text = dl_load.read_text()
    if MARK not in text:
        marker = "static int\nopen_verify (const char *name, int fd,"
        if marker not in text:
            sys.exit("open_verify definition not found")
        text = text.replace(marker, SIDECAR_HELPER + marker, 1)
        text, n = OPEN_VERIFY_OPEN.subn(lambda m: OPEN_VERIFY_OPEN_NEW, text, count=1)
        if n != 1:
            sys.exit("open_verify open site not found")
        dl_load.write_text(text)
    p = root / "sysdeps/unix/sysv/linux/rseq-internal.h"
    text = p.read_text()
    if MARK not in text:
        text = text.replace("#include <sys/rseq.h>", "#include <sys/rseq.h>\n\n/* OHOS_PATCHED: disable rseq registration. */\n#undef RSEQ_SIG", 1)
        p.write_text(text)
    dl_bti = root / "sysdeps/aarch64/dl-bti.c"
    if dl_bti.exists():
        bti_text = dl_bti.read_text()
        if MARK not in bti_text:
            bti_text = bti_text.replace("#include <sys/mman.h>", "#include <sys/mman.h>\n#include <sysdep.h>", 1)
            old_bti = "\tif (fd == -1)\n\t  /* Ignore failures for kernel mapped binaries.  */\n\t  __mprotect (start, len, prot);\n\telse\n\t  map->l_mach.bti_fail = __mmap (start, len, prot,\n\t\t\t\t\t MAP_FIXED|MAP_COPY|MAP_FILE,\n\t\t\t\t\t fd, off) == MAP_FAILED;"
            new_bti = "\t/* OHOS_PATCHED: avoid file-backed PROT_EXEC mmap(MAP_FIXED) in sandbox. */\n\t(void) fd; (void) off;\n\t/* JIT is opened once by the elfloader and stays on; closing it races other\n\t   JIT threads, so no prctl off after mprotect.  Re-opening is idempotent. */\n\tINTERNAL_SYSCALL_CALL (prctl, 0x6a6974L, 0, 0, 0, 0);\n\tif (__mprotect (start, len, prot) < 0)\n\t  __mprotect (start, len, prot & ~PROT_BTI);"
            if old_bti not in bti_text:
                sys.exit("dl-bti mmap pattern not found")
            bti_text = bti_text.replace(old_bti, new_bti, 1)
            dl_bti.write_text(bti_text)

    apply_single_gate(root)
    print("glibc OHOS patches applied to", root)


def apply_single_gate(root):
    gate_src = pathlib.Path(__file__).resolve().parent / "starshell_gate.c"
    shutil.copy2(gate_src, root / "sysdeps/unix/sysv/linux/aarch64/starshell_gate.c")

    # 1. Include starshell_gate.c in sysdep.c (compiled into both libc.so.6 and rtld).
    sysdep_c = root / "sysdeps/unix/sysv/linux/aarch64/sysdep.c"
    sc_text = sysdep_c.read_text()
    if MARK not in sc_text:
        sc_text += '\n/* OHOS_PATCHED: StarShell Single-Gate */\n#include "starshell_gate.c"\n'
        sysdep_c.write_text(sc_text)

    # 2. Export __starshell_syscall_gate and __starshell_register_hooks in Versions.
    versions = root / "sysdeps/unix/sysv/linux/aarch64/Versions"
    v_text = versions.read_text()
    if "__starshell_syscall_gate" not in v_text:
        v_text = v_text.replace(
            "__vdso_clock_getres;",
            "__vdso_clock_getres;\n    __starshell_syscall_gate;\n    __starshell_register_hooks;",
            1,
        )
        versions.write_text(v_text)

    # 3. Route INTERNAL_SYSCALL_RAW and DO_CALL in sysdep.h through __starshell_syscall_gate.
    sysdep_h = root / "sysdeps/unix/sysv/linux/aarch64/sysdep.h"
    sh_text = sysdep_h.read_text()
    if MARK not in sh_text:
        old_do_call = "# undef\tDO_CALL\n# define DO_CALL(syscall_name, args)\t\t\\\n    mov x8, SYS_ify (syscall_name);\t\t\\\n    svc 0"
        new_do_call = (
            "# undef\tDO_CALL\n"
            "# define DO_CALL(syscall_name, args)\t\t\\\n"
            "    stp x29, x30, [sp, #-16]!;\t\t\t\\\n"
            "    mov x29, sp;\t\t\t\t\\\n"
            "    mov x6, x5; mov x5, x4; mov x4, x3;\t\t\\\n"
            "    mov x3, x2; mov x2, x1; mov x1, x0;\t\t\\\n"
            "    mov x0, SYS_ify (syscall_name);\t\t\\\n"
            "    bl __starshell_syscall_gate;\t\t\\\n"
            "    ldp x29, x30, [sp], #16"
        )
        if old_do_call not in sh_text:
            sys.exit("DO_CALL pattern not found in sysdep.h")
        sh_text = sh_text.replace(old_do_call, new_do_call, 1)

        old_raw = (
            "# undef INTERNAL_SYSCALL_RAW\n"
            "# define INTERNAL_SYSCALL_RAW(name, nr, args...)\t\t\\\n"
            "  ({ long _sys_result;\t\t\t\t\t\t\\\n"
            "     {\t\t\t\t\t\t\t\t\\\n"
            "       LOAD_ARGS_##nr (args)\t\t\t\t\t\\\n"
            "       register long _x8 asm (\"x8\") = (name);\t\t\t\\\n"
            "       asm volatile (\"svc\t0\t// syscall \" # name     \\\n"
            "\t\t     : \"=r\" (_x0) : \"r\"(_x8) ASM_ARGS_##nr : \"memory\");\t\\\n"
            "       _sys_result = _x0;\t\t\t\t\t\\\n"
            "     }\t\t\t\t\t\t\t\t\\\n"
            "     _sys_result; })"
        )
        new_raw = (
            "/* OHOS_PATCHED: Single-Gate syscall routing */\n"
            "# if IS_IN (rtld)\n"
            "extern long __starshell_syscall_gate (long nr, long a0, long a1, long a2,\n"
            "                                      long a3, long a4, long a5) attribute_hidden;\n"
            "# else\n"
            "extern long __starshell_syscall_gate (long nr, long a0, long a1, long a2,\n"
            "                                      long a3, long a4, long a5);\n"
            "#  if IS_IN (libc)\n"
            "hidden_proto (__starshell_syscall_gate)\n"
            "#  endif\n"
            "# endif\n"
            "\n"
            "# undef INTERNAL_SYSCALL_RAW_SVC\n"
            "# define INTERNAL_SYSCALL_RAW_SVC(name, nr, args...)\t\t\\\n"
            "  ({ long _sys_result;\t\t\t\t\t\t\\\n"
            "     {\t\t\t\t\t\t\t\t\\\n"
            "       LOAD_ARGS_##nr (args)\t\t\t\t\t\\\n"
            "       register long _x8 asm (\"x8\") = (name);\t\t\t\\\n"
            "       asm volatile (\"svc\t0\t// raw syscall \" # name \\\n"
            "\t\t     : \"=r\" (_x0) : \"r\"(_x8) ASM_ARGS_##nr : \"memory\");\t\\\n"
            "       _sys_result = _x0;\t\t\t\t\t\\\n"
            "     }\t\t\t\t\t\t\t\t\\\n"
            "     _sys_result; })\n"
            "\n"
            "# define __SG_CALL_0(nr, ...) __starshell_syscall_gate ((long)(nr), 0, 0, 0, 0, 0, 0)\n"
            "# define __SG_CALL_1(nr, a0) __starshell_syscall_gate ((long)(nr), (long)(a0), 0, 0, 0, 0, 0)\n"
            "# define __SG_CALL_2(nr, a0, a1) __starshell_syscall_gate ((long)(nr), (long)(a0), (long)(a1), 0, 0, 0, 0)\n"
            "# define __SG_CALL_3(nr, a0, a1, a2) __starshell_syscall_gate ((long)(nr), (long)(a0), (long)(a1), (long)(a2), 0, 0, 0)\n"
            "# define __SG_CALL_4(nr, a0, a1, a2, a3) __starshell_syscall_gate ((long)(nr), (long)(a0), (long)(a1), (long)(a2), (long)(a3), 0, 0)\n"
            "# define __SG_CALL_5(nr, a0, a1, a2, a3, a4) __starshell_syscall_gate ((long)(nr), (long)(a0), (long)(a1), (long)(a2), (long)(a3), (long)(a4), 0)\n"
            "# define __SG_CALL_6(nr, a0, a1, a2, a3, a4, a5) __starshell_syscall_gate ((long)(nr), (long)(a0), (long)(a1), (long)(a2), (long)(a3), (long)(a4), (long)(a5))\n"
            "# define __SG_CALL_7(nr, a0, a1, a2, a3, a4, a5, a6) __starshell_syscall_gate ((long)(nr), (long)(a0), (long)(a1), (long)(a2), (long)(a3), (long)(a4), (long)(a5))\n"
            "\n"
            "# undef INTERNAL_SYSCALL_RAW\n"
            "# define INTERNAL_SYSCALL_RAW(name, nr, args...)\t\t\\\n"
            "  __SG_CALL_##nr (name, ##args)"
        )
        if old_raw not in sh_text:
            sys.exit("INTERNAL_SYSCALL_RAW pattern not found in sysdep.h")
        sh_text = sh_text.replace(old_raw, new_raw, 1)
        sysdep_h.write_text(sh_text)

    # 4. Route syscall() in syscall.S through __starshell_syscall_gate.
    syscall_s = root / "sysdeps/unix/sysv/linux/aarch64/syscall.S"
    ss_text = syscall_s.read_text()
    if MARK not in ss_text:
        old_ss = (
            "ENTRY (syscall)\n"
            "\tuxtw\tx8, w0\n"
            "\tmov\tx0, x1\n"
            "\tmov\tx1, x2\n"
            "\tmov\tx2, x3\n"
            "\tmov\tx3, x4\n"
            "\tmov\tx4, x5\n"
            "\tmov\tx5, x6\n"
            "\tmov\tx6, x7\n"
            "\tsvc\t0x0\n"
            "\tcmn\tx0, #4095\n"
            "\tb.cs\t1f\n"
            "\tRET\n"
            "1:\n"
            "\tb\tSYSCALL_ERROR\n"
            "PSEUDO_END (syscall)"
        )
        new_ss = (
            "/* OHOS_PATCHED: route syscall() through Single-Gate */\n"
            "ENTRY (syscall)\n"
            "\tstp\tx29, x30, [sp, #-16]!\n"
            "\tmov\tx29, sp\n"
            "\tuxtw\tx0, w0\n"
            "\tbl\t__starshell_syscall_gate\n"
            "\tldp\tx29, x30, [sp], #16\n"
            "\tcmn\tx0, #4095\n"
            "\tb.cs\t1f\n"
            "\tRET\n"
            "1:\n"
            "\tb\tSYSCALL_ERROR\n"
            "PSEUDO_END (syscall)"
        )
        if old_ss not in ss_text:
            sys.exit("syscall.S pattern not found")
        syscall_s.write_text(ss_text.replace(old_ss, new_ss, 1))

    # 5. Route cancellable path/tty/exec syscalls in syscall_cancel.S through Single-Gate.
    cancel_s = root / "sysdeps/unix/sysv/linux/aarch64/syscall_cancel.S"
    cs_text = cancel_s.read_text()
    if MARK not in cs_text:
        old_cs = (
            "\t/* Issue a 6 argument syscall, the nr [x1] being the syscall\n"
            "\t   number.  */\n"
            "\tmov\tx8, x1\n"
            "\tmov\tx0, x2\n"
            "\tmov\tx1, x3\n"
            "\tmov\tx2, x4\n"
            "\tmov\tx3, x5\n"
            "\tmov\tx4, x6\n"
            "\tmov\tx5, x7\n"
            "\tsvc\t0x0\n"
            "\n"
            "\t.globl __syscall_cancel_arch_end\n"
            "__syscall_cancel_arch_end:\n"
            "\tret"
        )
        new_cs = (
            "\t/* OHOS_PATCHED: route path/tty/exec syscalls through Single-Gate. */\n"
            "\tcmp\tx1, #56\t\t/* openat */\n"
            "\tb.eq\t2f\n"
            "\tcmp\tx1, #203\t/* connect */\n"
            "\tb.eq\t2f\n"
            "\tcmp\tx1, #29\t\t/* ioctl */\n"
            "\tb.eq\t2f\n"
            "\tcmp\tx1, #57\t\t/* close */\n"
            "\tb.eq\t2f\n"
            "\tcmp\tx1, #221\t/* execve */\n"
            "\tb.eq\t2f\n"
            "\tcmp\tx1, #281\t/* execveat */\n"
            "\tb.eq\t2f\n"
            "\tcmp\tx1, #437\t/* openat2 */\n"
            "\tb.eq\t2f\n"
            "\n"
            "\t/* Issue a 6 argument syscall, the nr [x1] being the syscall\n"
            "\t   number.  */\n"
            "\tmov\tx8, x1\n"
            "\tmov\tx0, x2\n"
            "\tmov\tx1, x3\n"
            "\tmov\tx2, x4\n"
            "\tmov\tx3, x5\n"
            "\tmov\tx4, x6\n"
            "\tmov\tx5, x7\n"
            "\tsvc\t0x0\n"
            "\n"
            "\t.globl __syscall_cancel_arch_end\n"
            "__syscall_cancel_arch_end:\n"
            "\tret\n"
            "2:\n"
            "\tstp\tx29, x30, [sp, #-16]!\n"
            "\tmov\tx29, sp\n"
            "\tmov\tx0, x1\n"
            "\tmov\tx1, x2\n"
            "\tmov\tx2, x3\n"
            "\tmov\tx3, x4\n"
            "\tmov\tx4, x5\n"
            "\tmov\tx5, x6\n"
            "\tmov\tx6, x7\n"
            "\tbl\t__starshell_syscall_gate\n"
            "\tldp\tx29, x30, [sp], #16\n"
            "\tret"
        )
        if old_cs not in cs_text:
            sys.exit("syscall_cancel.S pattern not found")
        cancel_s.write_text(cs_text.replace(old_cs, new_cs, 1))

    # 6. Keep vfork safe for user-space elfloader (fork semantics, raw svc 0).
    vfork_s = root / "sysdeps/unix/sysv/linux/aarch64/vfork.S"
    vf_text = vfork_s.read_text()
    if MARK not in vf_text:
        old_vf = "\tmov\tx0, #0x4111\t/* CLONE_VM | CLONE_VFORK | SIGCHLD */\n\tmov\tx1, sp\n\tDO_CALL (clone, 2)"
        new_vf = "\t/* OHOS_PATCHED: use fork-like clone without CLONE_VM for elfloader safety. */\n\tmov\tx0, #17\t\t/* SIGCHLD */\n\tmov\tx1, #0\n\tmov\tx8, SYS_ify (clone)\n\tsvc\t0"
        if old_vf not in vf_text:
            sys.exit("vfork.S pattern not found")
        vfork_s.write_text(vf_text.replace(old_vf, new_vf, 1))

    # 7. Keep posix_spawn safe for user-space elfloader (drop CLONE_VM | CLONE_VFORK)
    #    and give __spawni_child enough stack for Single-Gate + elfloader.
    spawni = root / "sysdeps/unix/sysv/linux/spawni.c"
    sp_text = spawni.read_text()
    if "CLONE_VM" in sp_text and "OHOS_PATCHED: drop CLONE_VM" not in sp_text:
        sp_text = sp_text.replace(
            "\t       | CLONE_VM\n\t       | CLONE_VFORK,",
            "\t       /* OHOS_PATCHED: drop CLONE_VM | CLONE_VFORK for elfloader safety. */ ,",
            1,
        )
    if "argv_size += (32 * 1024);" in sp_text:
        sp_text = sp_text.replace(
            "argv_size += (32 * 1024);",
            "argv_size += (256 * 1024); /* OHOS_PATCHED: room for Single-Gate + elfloader. */",
            1,
        )
    spawni.write_text(sp_text)


if __name__ == "__main__":
    main()