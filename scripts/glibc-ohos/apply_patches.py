#!/usr/bin/env python3
"""Apply StarShell/OHOS patches to a glibc 2.39 source tree.

1) dl-map-segments: file-backed PROT_EXEC mappings are denied in the app sandbox, so
   executable segments are mapped anonymously, filled via pread64, then mprotected with
   the JIT prctl (0x6a6974) toggled around mprotect.
2) clone3: sandbox seccomp kills clone3 with SIGSYS, so always use the clone fallback.
3) rseq: skip registration (the rseq syscall may also be trapped).
"""
import pathlib
import re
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
    "  INTERNAL_SYSCALL_CALL (prctl, 0x6a6974L, 0, 0, 0, 0);",
    "  int rc = __mprotect (map, length, c->prot);",
    "  INTERNAL_SYSCALL_CALL (prctl, 0x6a6974L, 0, 1, 0, 0);",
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
    p = root / "sysdeps/unix/sysv/linux/rseq-internal.h"
    text = p.read_text()
    if MARK not in text:
        text = text.replace("#include <sys/rseq.h>", "#include <sys/rseq.h>\n\n/* OHOS_PATCHED: disable rseq registration. */\n#undef RSEQ_SIG", 1)
        p.write_text(text)
    print("glibc OHOS patches applied to", root)


if __name__ == "__main__":
    main()
