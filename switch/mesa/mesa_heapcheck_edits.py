"""LSWTCS: watch nouveau's list of shader-code space (nouveau_heap.c) for stray writes.

2026-12-26 02:40, Episode 6 level 3: nouveau_heap_alloc read a garbage `next` (0x0002F8F4FFFFFFFF); the writer is unknown.
Every node now has a copy in a table of its own. lsw_nvheap_check(where) compares them: at each alloc / free, and where the
application calls it (gl_backend.cpp, kernel_stubs.cpp). A changed node is logged ([NVHEAP]: the changed bytes, the memory
around it, the last check that was still good) and put back from the copy, so the game goes on. Also logged: alloc / free
from a second thread (the list had no lock; it has one now) and the space running out / being rebuilt.
Applied after the other edits. Usage: python mesa_heapcheck_edits.py <mesa-src-dir>"""
import sys, os
p = os.path.join(sys.argv[1], 'src/gallium/drivers/nouveau/nouveau_heap.c')
s = open(p, newline='').read()

HELPERS = r'''#include "nouveau_heap.h"

/* LSWTCS (switch/mesa/mesa_heapcheck_edits.py): copies of the list's nodes, to catch stray writes */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define LSW_HC_MAX 16384
static struct { struct nouveau_heap *node; struct nouveau_heap copy; } lsw_hc[LSW_HC_MAX];
static unsigned lsw_hc_n, lsw_hc_bad, lsw_hc_foreign, lsw_hc_full;
static unsigned long lsw_hc_checks;
static struct nouveau_heap *lsw_hc_root;
static pthread_mutex_t lsw_hc_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t lsw_hc_owner;
static int lsw_hc_owned;
static const char *lsw_hc_good = "init";
unsigned lsw_nvheap_check(const char *where);
void lsw_nvheap_stats(unsigned *nodes, unsigned long *checks, unsigned *damaged, unsigned *foreign);

static void
lsw_hc_words(const char *what, const void *mem, unsigned bytes)
{
   const uint32_t *w = mem;
   char line[400];
   int len = 0;
   for (unsigned i = 0; i < bytes / 4; ++i)
      len += snprintf(line + len, sizeof line - len, " %08X", w[i]);
   printf("[NVHEAP]   %s %p:%s\n", what, mem, line);
}

/* Under the lock. Reads only nodes from the table, never a pointer out of the list. */
static unsigned
lsw_hc_check_locked(const char *where)
{
   unsigned bad = 0;
   ++lsw_hc_checks;
   for (unsigned i = 0; i < lsw_hc_n; ++i) {
      struct nouveau_heap *n = lsw_hc[i].node;
      if (!memcmp(n, &lsw_hc[i].copy, sizeof *n))
         continue;
      ++bad;
      if (++lsw_hc_bad <= 16) {
         /* the allocator's spans are 64 KB: stay inside this one */
         const uintptr_t a = (uintptr_t)n, lo = a & ~(uintptr_t)0xFFFF;
         const uintptr_t from = a - lo >= 96 ? a - 96 : lo;
         printf("[NVHEAP] DAMAGED node %u of %u at %p, found by '%s' on thread %p, last good check '%s' (check %lu)\n", i,
                lsw_hc_n, (void *)n, where, (void *)pthread_self(), lsw_hc_good, lsw_hc_checks);
         lsw_hc_words("is    ", n, sizeof *n);
         lsw_hc_words("should", &lsw_hc[i].copy, sizeof *n);
         if (a > from)
            lsw_hc_words("before", (const void *)from, (unsigned)(a - from));
         if (a + sizeof *n + 96 <= lo + 0x10000)
            lsw_hc_words("after ", n + 1, 96);
      }
      memcpy(n, &lsw_hc[i].copy, sizeof *n);
   }
   if (bad) {
      printf("[NVHEAP] %u node(s) put back, %u damaged so far\n", bad, lsw_hc_bad);
      fflush(stdout);
   }
   lsw_hc_good = where;
   return bad;
}

unsigned
lsw_nvheap_check(const char *where)
{
   unsigned bad;
   pthread_mutex_lock(&lsw_hc_mtx);
   bad = lsw_hc_check_locked(where);
   pthread_mutex_unlock(&lsw_hc_mtx);
   return bad;
}

void
lsw_nvheap_stats(unsigned *nodes, unsigned long *checks, unsigned *damaged, unsigned *foreign)
{
   pthread_mutex_lock(&lsw_hc_mtx);
   *nodes = lsw_hc_n; *checks = lsw_hc_checks; *damaged = lsw_hc_bad; *foreign = lsw_hc_foreign;
   pthread_mutex_unlock(&lsw_hc_mtx);
}

/* After a change made by this file: take the copies again. */
static void
lsw_hc_copy(void)
{
   lsw_hc_n = 0;
   for (struct nouveau_heap *n = lsw_hc_root; n && lsw_hc_n < LSW_HC_MAX; n = n->next, ++lsw_hc_n) {
      lsw_hc[lsw_hc_n].node = n;
      memcpy(&lsw_hc[lsw_hc_n].copy, n, sizeof *n);
   }
}

static void
lsw_hc_enter(const char *what)
{
   pthread_mutex_lock(&lsw_hc_mtx);
   if (!lsw_hc_owned) {
      lsw_hc_owned = 1;
      lsw_hc_owner = pthread_self();
   } else if (!pthread_equal(lsw_hc_owner, pthread_self()) && ++lsw_hc_foreign <= 16) {
      printf("[NVHEAP] %s on thread %p, the list was last changed by thread %p\n", what, (void *)pthread_self(),
             (void *)lsw_hc_owner);
      fflush(stdout);
      lsw_hc_owner = pthread_self();
   }
   lsw_hc_check_locked(what);
}

static int lsw_heap_alloc(struct nouveau_heap *heap, unsigned size, void *priv, struct nouveau_heap **res);
static void lsw_heap_free(struct nouveau_heap **res);

int
nouveau_heap_alloc(struct nouveau_heap *heap, unsigned size, void *priv, struct nouveau_heap **res)
{
   int ret;
   lsw_hc_enter("alloc");
   ret = lsw_heap_alloc(heap, size, priv, res);
   if (ret && ++lsw_hc_full <= 16) {
      printf("[NVHEAP] no room for %u bytes (%u nodes)\n", size, lsw_hc_n);
      fflush(stdout);
   }
   lsw_hc_copy();
   pthread_mutex_unlock(&lsw_hc_mtx);
   return ret;
}

void
nouveau_heap_free(struct nouveau_heap **res)
{
   lsw_hc_enter("free");
   lsw_heap_free(res);
   lsw_hc_copy();
   pthread_mutex_unlock(&lsw_hc_mtx);
}
'''
def rep(old, new):
    global s
    assert s.count(old) == 1, (old[:60], s.count(old))
    s = s.replace(old, new)

if 'lsw_nvheap_check' not in s:
    rep('int\nnouveau_heap_alloc(', 'static int\nlsw_heap_alloc(')
    rep('void\nnouveau_heap_free(', 'static void\nlsw_heap_free(')
    rep('#include "nouveau_heap.h"\n', HELPERS)
    rep('   *heap = r;\n   return 0;\n',
        '   *heap = r;\n'
        '   pthread_mutex_lock(&lsw_hc_mtx);\n   lsw_hc_root = r;\n   lsw_hc_copy();\n   pthread_mutex_unlock(&lsw_hc_mtx);\n'
        '   printf("[NVHEAP] shader-code space: %u KB, watched\\n", size >> 10);\n   fflush(stdout);\n'
        '   return 0;\n')
    # nvc0_screen_resize_text_area frees the library's node while the head still links to it: stop watching first
    rep('      return;\n   free(*heap);\n',
        '      return;\n   pthread_mutex_lock(&lsw_hc_mtx);\n   lsw_hc_root = NULL;\n   lsw_hc_n = 0;\n   pthread_mutex_unlock(&lsw_hc_mtx);\n'
        '   free(*heap);\n')
    open(p, 'w', newline='').write(s)
print('mesa_heapcheck_edits: ok')
