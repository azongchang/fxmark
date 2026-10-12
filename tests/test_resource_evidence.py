#!/usr/bin/env python3
"""Actual background preparation distinguishes ENOSPC, quota, memory and I/O errors."""
import os
from pathlib import Path
import subprocess
import tempfile

repo = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="fxmark-capacity-") as tmp:
    tmp = Path(tmp)
    source = tmp / "inject.c"
    source.write_text(r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static unsigned int opens, writes;
int open(const char *path, int flags, ...) {
    int (*real)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap);
        if ((strstr(path, "/n_") || strstr(path, "/u_")) && opens++ == 64) {
            errno = atoi(getenv("INJECT_ERRNO")); return -1;
        }
    }
    return real(path, flags, mode);
}
ssize_t write(int fd, const void *buffer, size_t count) {
    ssize_t (*real)(int, const void *, size_t) = dlsym(RTLD_NEXT, "write");
    if (count == 4096 && writes++ >= 64) {
        errno = atoi(getenv("INJECT_ERRNO")); return -1;
    }
    return real(fd, buffer, count);
}
''')
    library = tmp / "inject.so"
    subprocess.run(["cc", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                    str(source), "-ldl", "-o", str(library)], check=True)
    for bench in ("MRDL_bg", "MRDM_bg"):
        for error in (28, 122, 12, 5):
            inject_eio = error != 28
            root = tmp / f"{bench}-{error}"
            root.mkdir()
            env = dict(os.environ, LD_PRELOAD=str(library), FXMARK_FILE_LIMIT="1024",
                       FXMARK_MWUL_FILES="1024", FXMARK_MWUM_FILES="1024",
                       FXMARK_DWTL_PAGES="1024", FXMARK_PARALLEL_INIT="1",
                       FXMARK_INIT_TIMEOUT_SEC="10")
            env["INJECT_ERRNO"] = str(error)
            result = subprocess.run([str(repo / "bin/fxmark"), "--type", bench,
                                     "--ncore", "2", "--nbg", "1", "--duration", "1",
                                     "--directio", "0", "--root", str(root)],
                                    env=env, capture_output=True, text=True, timeout=15)
            output = result.stdout + result.stderr
            if inject_eio:
                assert result.returncode != 0 and f"ret={error}" in output, output
            else:
                assert "# CAPACITY_STOP " in output and "errno=28" in output, output
                assert "ret=28" in output or result.returncode == 0, output
                if bench in ("MWUL", "MWUM", "DWTL"):
                    assert "all_done=1" in output, output
            if error in (28, 122, 12):
                assert f"# RESOURCE_FAILURE phase=init operation=create_file" in output, output
                assert f"errno={error}" in output and "statvfs_errno=0" in output, output
                assert {28: "filesystem_capacity", 122: "quota", 12: "memory_allocation"}[error] in output, output
            else:
                assert "# RESOURCE_FAILURE" not in output, output
            print(f"PASS {bench} errno={error}: {'error preserved' if inject_eio else 'ENOSPC and capacity limit recorded'}")
