#!/usr/bin/env python3
"""Execute actual foreground readdir with EOF, timer stop and real I/O errors."""
import argparse
from pathlib import Path
import subprocess
import tempfile
root=Path(__file__).resolve().parents[1]
ap=argparse.ArgumentParser();ap.add_argument('--source',type=Path);args=ap.parse_args()
s=(args.source or root/'src/MRDL_bg.c').read_text();start=s.index('static int fg_work(');end=s.index('\nstatic int bg_work(',start)
prefix=r'''
#include <assert.h>
#include <stdint.h>
#include <errno.h>
#include <stddef.h>
#define PATH_MAX 4096
struct bench {int stop;};struct worker {struct bench *bench;double works;};
typedef int DIR;struct dirent {int unused;};
static struct bench bench;static DIR stream;static struct dirent item;
static int mode,opens,closes,reads;
static void set_test_root(struct worker *w,char *p) {p[0]=0;}
static DIR *opendir(const char *p) {
 ++opens;reads=0;if (mode==1) {errno=EACCES;return NULL;}return &stream;
}
static struct dirent *readdir(DIR *d) {
 assert(++reads<8); /* Repeated EOF must not be counted as directory entries. */
 if (mode==2) {errno=EAGAIN;return NULL;}
 if (mode==4 || mode==5) {if (mode==4) bench.stop=1;errno=EINTR;return NULL;}
 if (reads<=2) return &item;return NULL;
}
static int readdir_r(DIR *d,struct dirent *e,struct dirent **r) {errno=0;*r=readdir(d);return errno;}
static int closedir(DIR *d) {
 if (++closes==2) bench.stop=1;
 if (mode==3) {errno=EIO;return -1;}return 0;
}
'''
main=r'''
int main(void) {
 for (mode=0;mode<6;mode++) {
  struct worker w={&bench,0};bench.stop=opens=closes=reads=0;errno=0;
  int ret=fg_work(&w);
  if (mode==0) {assert(!ret && opens==2 && closes==2 && w.works==4);}
  if (mode==1) {assert(ret==EACCES && !closes && !w.works);}
  if (mode==2) {assert(ret==EAGAIN && closes==1 && !w.works);}
  if (mode==3) {assert(ret==EIO && closes==1 && w.works==2);}
  if (mode==4) {assert(!ret && closes==1 && !w.works);}
  if (mode==5) {assert(ret==EINTR && closes==1 && !w.works);}
 }
 return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='fxmark-mrdl-bg-') as tmp:
    cfile,binary=Path(tmp)/'test.c',Path(tmp)/'test'
    cfile.write_text(prefix+s[start:end]+main)
    subprocess.run(['cc','-std=gnu11','-Wall','-Wno-unused-function','-Wno-misleading-indentation','-fsanitize=undefined',str(cfile),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True,timeout=3)
print('PASS MRDL_bg actual foreground: EOF counts, timer-stop EINTR, open/read/close and external EINTR propagation')
