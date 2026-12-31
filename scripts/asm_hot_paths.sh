#!/usr/bin/env bash
# ============================================================================
# asm_hot_paths.sh (section 14): disassembly analysis of the hot paths.
#
# Disassembles the non-inline entry points of the release library and
# counts their instructions (plus, where the toolchain allows, the loads
# and stores) so per-operation instruction counts can be quoted with the
# build they came from. The INLINE parts of the fast path (the TLS bin pop
# in fast_alloc.h) are inlined into every caller by design; this script
# covers the out-of-line symbols the slow paths live in.
#
# Usage:
#   ./scripts/asm_hot_paths.sh [path-to-libfast_alloc.a]
#                              [--disasm SYMBOL_PREFIX]   # print a listing
#
# Output: one line per symbol: instructions, loads, stores, branches, and
# the symbol name. Markdown-friendly (| table).
# ============================================================================
set -euo pipefail

LIB="${1:-build/libfast_alloc.a}"
if [ ! -f "$LIB" ]; then
    echo "asm_hot_paths: no library at $LIB (build one with cmake first)" >&2
    exit 2
fi

# The out-of-line hot-path symbols of the allocator (release build): the
# public entry points and the slow-path bodies they route to.
SYMBOLS=(
    "FastAlloc::fast_malloc(unsigned long)"
    "FastAlloc::fast_free(void*)"
    "FastAlloc::fast_free_sized(void*, unsigned long)"
    "FastAlloc::fast_calloc(unsigned long, unsigned long)"
    "FastAlloc::fast_realloc(void*, unsigned long)"
    "FastAlloc::fast_aligned_alloc(unsigned long, unsigned long)"
    "FastAlloc::TLSCache::AllocateBlockSlow(unsigned long)"
    "FastAlloc::TLSCache::DeallocateBlockSlow(unsigned long)"
    "FastAlloc::TLSCache::AllocateLargeCached(unsigned long)"
    "FastAlloc::TLSCache::DeallocateLargeCached(void*, unsigned long)"
    "FastAlloc::GlobalHeap::AllocateBatch(unsigned long, unsigned long, unsigned long&, unsigned int, unsigned long*)"
)

OBJDUMP="objdump"
command -v "$OBJDUMP" >/dev/null 2>&1 || { echo "objdump not found" >&2; exit 2; }

# objdump works on one object at a time; find the archive member that has
# the symbol.
emit() {
    local sym="$1"
    local listing total loads stores branches jumps
    listing="$("$OBJDUMP" -d -C "$LIB" 2>/dev/null | awk -v sym="$sym" '
        BEGIN { in_func = 0 }
        /^[0-9a-f]+ </ {
            if (index($0, "<" sym ">")) { in_func = 1; next }
            else if (in_func) { in_func = 0 }
        }
        in_func && $0 ~ /^[[:space:]]*[0-9a-f]+:/ { print }
    ')"
    total="$(grep -cE '^[[[:space:]]*[0-9a-f]+:' <<<"$listing" || true)"
    loads="$(grep -cE '\bmov[a-z]*[[:space:]]' <<<"$listing" || true)"
    stores="$(grep -cE ',%[re][a-z]{2}$|,%[re]si$' <<<"$listing" || true)"
    branches="$(grep -cE '\bj[a-z]+ |call' <<<"$listing" || true)"
    if [ "$total" -eq 0 ]; then
        return
    fi
    printf "| %s | %s | %s | %s | %s |\n" "$(echo "$sym" | sed 's/|/\\|/g')" \
        "$total" "$loads" "$stores" "$branches"
}

echo "| symbol (release build, -O3) | instructions | data moves | stores (approx) | branches+calls |"
echo "| --- | --- | --- | --- | --- |"
for sym in "${SYMBOLS[@]}"; do
    emit "$sym"
done

if [ "${2:-}" = "--disasm" ]; then
    echo
    echo "Full disassembly: objdump -d -C $LIB | c++filt | less"
    echo "Per-op hot path (the inline TLS pop/push) lives in callers; see"
    echo "include/fast_alloc.h and src/tls_cache.h."
fi
