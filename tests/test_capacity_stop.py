#!/usr/bin/env python3
"""Exercise actual FXMark preparation and finite completion with ENOSPC injection."""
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
        if ((strstr(path, "/n_") || strstr(path, "/u_")) && opens++ >= 64) {
            errno = getenv("INJECT_EIO") ? EIO : ENOSPC; return -1;
        }
    }
    return real(path, flags, mode);
}
ssize_t write(int fd, const void *buffer, size_t count) {
    ssize_t (*real)(int, const void *, size_t) = dlsym(RTLD_NEXT, "write");
    if (count == 4096 && writes++ >= 64) {
        errno = getenv("INJECT_EIO") ? EIO : ENOSPC; return -1;
    }
    return real(fd, buffer, count);
}
''')
    library = tmp / "inject.so"
    subprocess.run(["cc", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                    str(source), "-ldl", "-o", str(library)], check=True)
    for bench in ("MRDL", "MWRM", "MWCL", "MWUL", "MWUM", "DWTL"):
        for inject_eio in (False, True):
            root = tmp / f"{bench}-{inject_eio}"
            root.mkdir()
            env = dict(os.environ, LD_PRELOAD=str(library), FXMARK_FILE_LIMIT="1024",
                       FXMARK_MWUL_FILES="1024", FXMARK_MWUM_FILES="1024",
                       FXMARK_DWTL_PAGES="1024", FXMARK_PARALLEL_INIT="1",
                       FXMARK_INIT_TIMEOUT_SEC="10")
            env.pop("INJECT_EIO", None)
            if inject_eio:
                env["INJECT_EIO"] = "1"
            result = subprocess.run([str(repo / "bin/fxmark"), "--type", bench,
                                     "--ncore", "2", "--nbg", "0", "--duration", "1",
                                     "--directio", "0", "--root", str(root)],
                                    env=env, capture_output=True, text=True, timeout=15)
            output = result.stdout + result.stderr
            if inject_eio:
                assert result.returncode != 0 and "ret=5" in output, output
            else:
                assert result.returncode == 0, output
                assert "# CAPACITY_STOP " in output and "errno=28" in output, output
                assert "# ERROR" not in output, output
                if bench in ("MWUL", "MWUM", "DWTL"):
                    assert "all_done=1" in output, output
            print(f"PASS {bench}: {'EIO remains failure' if inject_eio else 'ENOSPC recorded, normal completion'}")
