// SPDX-License-Identifier: MIT
// amdgpuctl: the amdgpu renderer's self-test alone, for a check on the phone before a boot (the Galaxy S24's Xclipse:
// sgpu at /dev/dri/renderD128). Run from adb shell or the app's own shell:
//   amdgpuctl [-v] [node]
// Prints the node's driver, then each "gpu: self-test: PASS ..." line, or the FAIL line; exits 0 when all passed.
#include "gpu3d.h"
#include <stdio.h>
#include <string.h>

static int verbose;

static void log_line(int level, const char *line)
{
  if (level <= 1 || verbose) printf("%s\n", line);
  fflush(stdout);
}

int main(int argc, char **argv)
{
  const char *node = XH_AMDGPU_NODE, *why = "";
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-v")) verbose = 1;
    else if (argv[i][0] == '-') { fprintf(stderr, "usage: %s [-v] [node]\n", argv[0]); return 2; }
    else node = argv[i];
  }
  char what[160];
  if (xh_amdgpu_node_check(node, what, sizeof what)) { printf("amdgpuctl: %s\n", what); return 1; }
  printf("amdgpuctl: %s: %s\n", node, what);
  if (xh_gpu3d_amdgpu_selftest(node, log_line, &why)) { printf("amdgpuctl: FAIL\n"); return 1; }
  printf("amdgpuctl: all PASS\n");
  return 0;
}
