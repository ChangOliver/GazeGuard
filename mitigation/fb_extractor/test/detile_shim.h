// Shims so the detile code extracted from kernel.c compiles in userspace.
// Used by detile_test; see the Makefile.
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define PAGE_SIZE 4096
#define ERANGE 34
#define ENODATA 61
#define EINVAL 22
#define pr_info(...)
#define pr_warn(...)
#define min_t(T, a, b) ((T)(a) < (T)(b) ? (T)(a) : (T)(b))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
typedef unsigned long pgoff_t;
struct page { uint8_t *mem; };
struct address_space { uint8_t *base; };
static struct page pg;
static struct page *find_get_page(struct address_space *m, pgoff_t i) { pg.mem = m->base + i * PAGE_SIZE; return &pg; }
static void *kmap_atomic(struct page *p) { return p->mem; }
static void kunmap_atomic(void *a) { (void)a; }
static void put_page(struct page *p) { (void)p; }
static void drm_clflush_virt_range(void *a, unsigned long l) { (void)a; (void)l; }
