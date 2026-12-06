#!/bin/sh
# check_glibc_versions.sh <lib.so> <base-version>
#
# Fail unless <lib.so> exports each newer-GLIBC interposer at BOTH the base
# version (default, for binaries built against older glibc) and the version
# current glibc uses. ld.so binds a versioned reference only to that exact
# version, so a missing one silently bypasses the interposer.
set -u
lib=$1; base=$2
syms=$(readelf --dyn-syms -W "$lib" | awk '$4 == "FUNC" && $5 == "GLOBAL" {print $8}')
echo "$syms" | grep -E '^(pthread_create|reallocarray|free_sized|free_aligned_sized)@' | sort
bad=0
for want in "pthread_create@@$base" pthread_create@GLIBC_2.34 \
            "reallocarray@@$base" reallocarray@GLIBC_2.26 \
            "free_sized@@$base" free_sized@GLIBC_2.43 \
            "free_aligned_sized@@$base" free_aligned_sized@GLIBC_2.43 \
            "pthread_exit@@$base"; do
  if echo "$syms" | grep -qx "$want"; then echo "  ok      $want"; else echo "  MISSING $want"; bad=1; fi
done
exit $bad
