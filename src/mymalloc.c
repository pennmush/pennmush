/**
 * \file mymalloc.c
 *
 * \brief Malloc wrapper file.
 *
 * Two things in this file:
 *
 * -# It has the mush_FOO() wrapper functions for
 *     malloc()/calloc()/realloc()/free(). These are used to keep
 *     track of reference counts when the mem_check config option is
 *     turned on in mush.cnf. Use them instead of plain
 *     malloc()/free()/etc.
 *
 *  -# It has the slab allocator.  The slab allocator should be used
 *     for small, frequently allocated fixed-size objects. (Structs,
 *     but not strings, basically), to cut down on system malloc
 *     overhead. Each time you allocate an object, a bit more space
 *     than what you requested is used -- there are some bytes before
 *     or after (Or both) what you can use that the malloc system uses
 *     to keep track of important things. With lots of small objects,
 *     this adds to a lot of bytes. A slab allocator knows that it
 *     will only be dealing with objects of a fixed size, so it can be
 *     more intelligent but less general-purpose and use a lot less
 *     overhead.
 *
 */

#include "mymalloc.h"
#include "tests.h"

#include <stdlib.h>
#include <limits.h>
#include <assert.h>
#include <errno.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif
#ifdef HAVE_INTTYPES_H
#include <inttypes.h>
#endif
#ifdef WIN32
#include <windows.h>
#endif

#include "conf.h"
#include "dbdefs.h"
#include "log.h"
#include "memcheck.h"
#include "strutil.h"

#ifdef WIN32
#define SZT "I64u"
#else
#define SZT "zu"
#endif

/** A malloc wrapper that tracks type of allocation.
 * This should be used in preference to malloc() when possible,
 * to enable memory leak tracing with MEM_CHECK.
 * \param bytes bytes to allocate.
 * \param check string to label allocation with.
 * \return allocated block of memory or NULL.
 */
void *
mush_malloc(size_t bytes, const char *check)
{
  void *ptr;

#ifdef HAVE_SSE42
  if (strcmp(check, "string") == 0 ||
      strcmp(check, "descriptor_raw_input") == 0)
    bytes += 16;
#endif

  ptr = malloc(bytes);
  if (!ptr)
    do_rawlog(LT_TRACE, "mush_malloc failed to malloc %" SZT " bytes for %s",
              bytes, check);
  add_check(check);
  return ptr;
}

/** Like mush_malloc(), but ensures the returned memory is
 * zero'ed out.
 *
 * \param bytes amount of memory to allocate.
 * \param check string to label allocation with.
 * \return allocated block of memory or NULL.
 */
void *
mush_malloc_zero(size_t bytes, const char *check)
{
  void *ptr = calloc(bytes, 1);
  if (!ptr)
    do_rawlog(LT_TRACE,
              "mush_malloc_zero failed to allocate %" SZT " bytes for %s",
              bytes, check);
  add_check(check);
  return ptr;
}

/** A calloc wrapper that tracks type of allocation.
 * Use in preference to calloc() when possible to enable
 * memory leak checking.
 * \param count number of elements to allocate
 * \param size size of each element
 * \param check string to label allocation with
 * \return allocated zeroed out block or NULL
 */
void *
mush_calloc(size_t count, size_t size, const char *check)
{
  void *ptr;

  ptr = calloc(count, size);
  if (!ptr)
    do_rawlog(LT_TRACE, "mush_calloc failed to allocate %" SZT " bytes for %s",
              size * count, check);
  add_check(check);
  return ptr;
}

/** A realloc wrapper that tracks type of allocation.
 * Use in preference to realloc() when possible to enable
 * memory leak checking.
 * \param ptr pointer to resize
 * \param newsize what to resize it to
 * \param check string to label with
 * \param filename file name it was called from
 * \param line line it called from
 */
void *
mush_realloc_where(void *restrict ptr, size_t newsize,
                   const char *restrict check, const char *restrict filename,
                   int line)
{
  void *newptr;

  newptr = realloc(ptr, newsize);

  if (!ptr)
    add_check(check);
  else if (newsize == 0)
    del_check(check, filename, line);

  return newptr;
}

/** A free wrapper that tracks type of allocation.
 * If mush_malloc() gets the memory, mush_free() should free it
 * to enable memory leak tracing with MEM_CHECK.
 * \param ptr pointer to block of member to free.
 * \param check string to label allocation with.
 * \param filename file name it was called from
 * \param line line it called from
 */
void
mush_free_where(void *restrict ptr, const char *restrict check,
                const char *restrict filename, int line)
{
#ifdef DEBUG
  if (strstr(check, "pcre")) {
    do_rawlog(LT_TRACE,
              "pcre allocation at %s:%d should be freed with pcre2_code_free",
              filename, line);
  }
#endif
  del_check(check, filename, line);
  free(ptr);
  return;
}

/** Turn on lots of noisy debug info in log/trace.log */
/* #define SLAB_DEBUG */

/* Slab allocator functions */
/** A struct that represents an unallocated object */
struct slab_page_list {
  struct slab_page_list *next;
};

/** A struct that represents one page's worth of objects */
struct slab_page {
  int nalloced;           /**< Number of objects allocated from this page */
  int nfree;              /**< Number of objects on this page's free list */
  void *last_obj;         /**< Pointer to last object in page. */
  struct slab_page *next; /**< Pointer to next allocated page */
  struct slab_page *prev; /**< Pointer to previous allocated page */
  struct slab_page *avail_next; /**< Next page with free objects */
  struct slab_page *avail_prev; /**< Previous page with free objects */
  struct slab_page_list
    *freelist; /**< Pointer to list of unallocated objects */
};

/** Struct for a slab allocator */
struct slab {
  char name[64];           /**< Name of the slab */
  int item_size;           /**< Size of the objects this slab returns */
  int items_per_page;      /**< Number of objects that fit into a page */
  ptrdiff_t data_offset;   /**< offset from start of the page where objects
                        are allocated from. */
  bool fill_strategy;      /**< How to find empty nodes? true for
                              FIRST_FIT, false for BEST_FIT. */
  bool keep_last_empty;    /**< False if empty pages are always deleted,
                              true to keep an empty page if it is the
                              only allocated page. */
  int hintless_threshold;  /**< See documentation for
                              SLAB_HINTLESS_THRESHOLD option */
  struct slab_page *slabs; /**< Pointer to the head of the list of
                              allocated pages. */
  struct slab_page *avail; /**< Head of the list of pages that have at
                              least one free object. */
  uintptr_t page_mask;     /**< Mask that turns the address of an object
                              into the address of its page. */
  bool aligned;            /**< True as long as every page is aligned on
                              a multiple of the page size and is in
                              page_table, which lets the page of an object
                              be found by masking its address instead of
                              searching. */
  int page_shift;          /**< log2 of the page size */
  uintptr_t *page_table;   /**< Hash table of the addresses of this slab's
                              pages, open addressing with linear probing.
                              0 marks an empty slot. A masked address is
                              only used as a page once it is found here. */
  size_t page_table_size;  /**< Number of slots, 0 or a power of two */
  size_t page_table_count; /**< Number of pages in page_table */
};

/** Create a new slab allocator.
 * \param name The name of the allocator
 * \param item_size The size of objects to be allocated. It must be smaller
 * than the size of a VM page (Usually 4 or 8 k)
 * \return a pointer to the new slab allocator.
 */
slab *
slab_create(const char *name, size_t item_size)
{
  struct slab *sl;
  size_t pgsize, offset;

  sl = malloc(sizeof(struct slab));
  pgsize = mush_getpagesize();
  offset = sizeof(struct slab_page);
  /* Start the objects 16-byte aligned */
  offset += sizeof(struct slab_page) % 16;
  sl->data_offset = offset;
  mush_strncpy(sl->name, name, 64);
  sl->fill_strategy = 1;
  sl->keep_last_empty = 0;
  sl->hintless_threshold = 0;
  sl->slabs = NULL;
  sl->avail = NULL;
  sl->page_mask = ~((uintptr_t) pgsize - 1);
  sl->aligned = true;
  for (sl->page_shift = 0; ((size_t) 1 << sl->page_shift) < pgsize;
       sl->page_shift++)
    ;
  sl->page_table = NULL;
  sl->page_table_size = 0;
  sl->page_table_count = 0;
  if (item_size < sizeof(void *))
    item_size = sizeof(void *);
  /* Align objects after the first with the size of a pointer */
  item_size += item_size % sizeof(void *);
  sl->item_size = item_size;
  sl->items_per_page = (pgsize - offset) / item_size;

  if (item_size >= (pgsize - offset)) {
    do_rawlog(LT_TRACE,
              "slab(%s): item_size of %lu bytes is too large for a "
              "pagesize of %lu bytes. Using malloc() for allocations "
              "from this slab.",
              name, (unsigned long) item_size, (unsigned long) pgsize);
    sl->items_per_page = 0;
    return sl;
  }

  return sl;
}

/** Set a slab allocator option
 * \param sl the allocator
 * \param opt The option to set
 * \param val Value to set option too (Not meaningful for all options)
 */
void
slab_set_opt(slab *sl, enum slab_options opt,
             int val __attribute__((__unused__)))
{
  if (!sl)
    return;
  switch (opt) {
  case SLAB_ALLOC_FIRST_FIT:
    sl->fill_strategy = 1;
    break;
  case SLAB_ALLOC_BEST_FIT:
    sl->fill_strategy = 0;
    break;
  case SLAB_ALWAYS_KEEP_A_PAGE:
    sl->keep_last_empty = val;
    break;
  case SLAB_HINTLESS_THRESHOLD:
    sl->hintless_threshold = val;
    break;
  default:
    /* Unknown option */
    break;
  }
}

/** Add a page to the head of a slab's list of pages with free objects.
 * The page must not already be on it. */
static void
slab_avail_push(struct slab *sl, struct slab_page *sp)
{
  sp->avail_prev = NULL;
  sp->avail_next = sl->avail;
  if (sl->avail)
    sl->avail->avail_prev = sp;
  sl->avail = sp;
}

/** Take a page off a slab's list of pages with free objects. */
static void
slab_avail_remove(struct slab *sl, struct slab_page *sp)
{
  if (sp->avail_prev)
    sp->avail_prev->avail_next = sp->avail_next;
  else
    sl->avail = sp->avail_next;
  if (sp->avail_next)
    sp->avail_next->avail_prev = sp->avail_prev;
  sp->avail_next = sp->avail_prev = NULL;
}

/** Slot in a slab's page table where the search for a page starts. */
static size_t
slab_page_slot(const struct slab *sl, uintptr_t addr)
{
  return ((size_t) (addr >> sl->page_shift) * 2654435761U) &
         (sl->page_table_size - 1);
}

/** Is an address the start of one of a slab's pages?
 * Only looks at the slab's own table, never at the address itself.
 */
static bool
slab_page_known(const struct slab *sl, uintptr_t addr)
{
  size_t i;

  if (sl->page_table_count == 0)
    return false;
  for (i = slab_page_slot(sl, addr); sl->page_table[i];
       i = (i + 1) & (sl->page_table_size - 1)) {
    if (sl->page_table[i] == addr)
      return true;
  }
  return false;
}

/** Stop finding pages by address. Used when a page isn't aligned or the
 * page table can't grow; the slab searches its page list from then on.
 */
static void
slab_stop_aligned(struct slab *sl)
{
  sl->aligned = false;
  free(sl->page_table);
  sl->page_table = NULL;
  sl->page_table_size = 0;
  sl->page_table_count = 0;
}

/** Add a page to a slab's page table, growing it to keep it at most
 * half full.
 * 
eturn false if memory for the table couldn't be allocated.
 */
static bool
slab_page_register(struct slab *sl, uintptr_t addr)
{
  size_t i;

  if ((sl->page_table_count + 1) * 2 > sl->page_table_size) {
    uintptr_t *old = sl->page_table;
    size_t oldsize = sl->page_table_size;
    size_t newsize = oldsize ? oldsize * 2 : 64;
    uintptr_t *table = calloc(newsize, sizeof *table);

    if (!table)
      return false;
    sl->page_table = table;
    sl->page_table_size = newsize;
    for (i = 0; i < oldsize; i++) {
      if (old[i]) {
        size_t j = slab_page_slot(sl, old[i]);
        while (table[j])
          j = (j + 1) & (newsize - 1);
        table[j] = old[i];
      }
    }
    free(old);
  }

  i = slab_page_slot(sl, addr);
  while (sl->page_table[i])
    i = (i + 1) & (sl->page_table_size - 1);
  sl->page_table[i] = addr;
  sl->page_table_count += 1;
  return true;
}

/** Take a page out of a slab's page table. */
static void
slab_page_unregister(struct slab *sl, uintptr_t addr)
{
  size_t mask = sl->page_table_size - 1;
  size_t i, j;

  if (sl->page_table_count == 0)
    return;
  for (i = slab_page_slot(sl, addr); sl->page_table[i] != addr;
       i = (i + 1) & mask) {
    if (!sl->page_table[i])
      return; /* Not there */
  }
  /* Empty the slot, then move back any later entry of the same run that
     can no longer be reached from its starting slot. */
  sl->page_table[i] = 0;
  sl->page_table_count -= 1;
  for (j = (i + 1) & mask; sl->page_table[j]; j = (j + 1) & mask) {
    size_t k = slab_page_slot(sl, sl->page_table[j]);
    if ((j > i && (k <= i || k > j)) || (j < i && (k <= i && k > j))) {
      sl->page_table[i] = sl->page_table[j];
      sl->page_table[j] = 0;
      i = j;
    }
  }
}

/** Allocate a new page and link it into the allocator's lists of pages.
 * \param sl Allocator to create the page for.
 * \return new page, or NULL
 */
static struct slab_page *
slab_alloc_page(struct slab *sl)
{
  struct slab_page *sp;
  uint8_t *page = NULL;
  int n;
  int pgsize;

  pgsize = mush_getpagesize();

#ifdef HAVE_POSIX_MEMALIGN
  /* Used to use valloc() here, but on some systems, memory returned by
     valloc() can't be passed to free(). Those same systems probably won't have
     posix_memalign. Deal.
   */
  n = posix_memalign((void **) &page, pgsize, pgsize);
  if (n != 0) {
    do_rawlog(LT_ERR, "Unable to allocate %d bytes via posix_memalign: %s",
              pgsize, strerror(n));
    page = malloc(pgsize);
  }
#else
  page = malloc(pgsize);
#endif
  if (!page)
    return NULL;
  if (sl->aligned && (((uintptr_t) page & ~sl->page_mask) ||
                      !slab_page_register(sl, (uintptr_t) page))) {
    /* Not aligned on a page boundary, or no memory to remember it, so
       objects can no longer be mapped to their page by address. Fall
       back to searching the page list. */
    slab_stop_aligned(sl);
  }
  memset(page, 0, pgsize);

  sp = (struct slab_page *) page;
  sp->nfree = sl->items_per_page;
  sp->nalloced = 0;
  sp->freelist = NULL;
  page = page + sl->data_offset;
  for (n = 0; n < sl->items_per_page; n++) {
    struct slab_page_list *item = (struct slab_page_list *) page;
    page += sl->item_size;
    item->next = sp->freelist;
    sp->freelist = item;
  }
  sp->last_obj = sp->freelist;
  sp->prev = NULL;
  sp->next = sl->slabs;
  if (sl->slabs)
    sl->slabs->prev = sp;
  sl->slabs = sp;
  slab_avail_push(sl, sp);
#ifdef SLAB_DEBUG
  do_rawlog(LT_TRACE,
            "Allocating page starting at %p for slab(%s).\n\tFirst "
            "object allocated at %p, last object at %p",
            (void *) sp, sl->name, (void *) (sp + sl->data_offset),
            sp->last_obj);
#endif

  return sp;
}

/** Allocate a new object from a page
 * \param sl the allocator the page belongs to.
 * \param where the page to allocate from.
 * \return pointer to object, or NULL if no room left on page
 */
static void *
slab_alloc_obj(struct slab *sl, struct slab_page *where)
{
  struct slab_page_list *obj;

  if (!where)
    return NULL;

  obj = where->freelist;
  if (obj == NULL)
    return NULL;

  where->freelist = obj->next;
  where->nalloced += 1;
  where->nfree -= 1;
  if (where->nfree == 0)
    slab_avail_remove(sl, where);

  return obj;
}

/** Find the page an object was allocated from.
 * \param sl the allocator.
 * \param obj the object.
 * \return the page, or NULL if the object does not belong to the slab.
 */
static struct slab_page *
slab_find_page(const struct slab *sl, const void *obj)
{
  struct slab_page *page;

  if (sl->aligned) {
    /* Every page of the slab is in page_table, so if the masked address
       isn't there, obj isn't from this slab and nothing at that address
       may be read. */
    uintptr_t addr = (uintptr_t) obj & sl->page_mask;
    if (!slab_page_known(sl, addr))
      return NULL;
    page = (struct slab_page *) addr;
    if (obj > (const void *) page && obj <= (const void *) page->last_obj)
      return page;
    return NULL;
  }

  for (page = sl->slabs; page; page = page->next) {
    if (obj > (const void *) page && obj <= (const void *) page->last_obj)
      return page;
  }
  return NULL;
}

/** Return a new object allocated from a slab.
 * \param sl the slab  allocator
 * \param hint If non-NULL, try to allocate new object on the same page.
 * \return pointer to object, or NULL
 */
void *
slab_malloc(slab *sl, const void *hint)
{
  if (!sl)
    return NULL;

  /* If objects are too big to fit in a single page, use plain malloc */
  if (sl->items_per_page == 0)
    return malloc(sl->item_size);

  if (sl->fill_strategy && sl->hintless_threshold == 0) {
    /* First fit with no threshold, the default: use the hint's page if
       there is one and it has room, otherwise any page with room. No
       searching needed. */
    if (hint) {
      struct slab_page *page = slab_find_page(sl, hint);
      if (page && page->nfree > 0)
        return slab_alloc_obj(sl, page);
    }
    if (sl->avail)
      return slab_alloc_obj(sl, sl->avail);
    return slab_alloc_obj(sl, slab_alloc_page(sl));
  }

  if (!hint) {
    /* Use first empty spot. */
    struct slab_page *page, *best = NULL;
    int best_free = INT_MAX;
    for (page = sl->avail; page; page = page->avail_next) {
      if (page->nfree > sl->hintless_threshold && sl->fill_strategy)
        /* First fit */
        return slab_alloc_obj(sl, page);
      else if (page->nfree > sl->hintless_threshold) {
        /* Best fit */
        if (page->nfree < best_free) {
          best_free = page->nfree;
          best = page;
          if (best->nfree == sl->hintless_threshold + 1)
            break;
        }
      }
    }

    if (best)
      return slab_alloc_obj(sl, best);

    /* All pages are full; allocate a new one */
    return slab_alloc_obj(sl, slab_alloc_page(sl));
  } else {
    /* Okay. We have a hint for where to allocate the object. Find the
       page the hint is on. */
    struct slab_page *page = slab_find_page(sl, hint);
    if (page) {
      /* If there's space, use this page, otherwise, if using
         first-fit, use the first page with room if using best-fit,
         see if the next or previous page has room, otherwise,
         normal best-fit match */
      if (page->nfree > 0)
        return slab_alloc_obj(sl, page);
      if (sl->fill_strategy)
        return slab_malloc(sl, NULL);
      else if (page->next && page->next->nfree > 0)
        return slab_alloc_obj(sl, page->next);
      else if (page->prev && page->prev->nfree > 0)
        return slab_alloc_obj(sl, page->prev);
      else
        return slab_malloc(sl, NULL);
    }
/* This should never be reached, but handle it anyways. */
#ifdef SLAB_DEBUG
    do_rawlog(LT_TRACE, "page hint %p not found in slab(%s)", (void *) hint,
              sl->name);
#endif
    return slab_alloc_obj(sl, slab_alloc_page(sl));
  }
  return NULL;
}

/** Free an allocated slab object
 * \param sl the slab allocator
 * \param obj the object to free
 */
void
slab_free(slab *sl, void *obj)
{
  struct slab_page *page;
  struct slab_page_list *item = obj;

  /* If objects are too big to fit in a single page, use plain free */
  if (sl->items_per_page == 0) {
    free(obj);
    return;
  }

  /* Find the page the object is on and push it into that page's free list */
  page = slab_find_page(sl, obj);
  if (!page) {
    /* Ooops. An object not allocated by this allocator! */
    do_rawlog(LT_TRACE, "Attempt to free object %p not allocated by slab(%s)",
              obj, sl->name);
    return;
  }

#ifdef SLAB_DEBUG
  {
    struct slab_page_list *scan;
    for (scan = page->freelist; scan; scan = scan->next)
      if (item == scan)
        do_rawlog(
          LT_TRACE,
          "Attempt to free already free object %p from page %p of slab(%s)",
          (void *) item, (void *) page, sl->name);
  }
#endif
  item->next = page->freelist;
  page->freelist = item;
  page->nalloced -= 1;
  page->nfree += 1;
#ifdef SLAB_DEBUG
  assert(page->nalloced >= 0 && page->nalloced <= sl->items_per_page);
  assert(page->nfree >= 0 && page->nfree <= sl->items_per_page);
#endif
  if (page->nfree == 1)
    slab_avail_push(sl, page); /* Was full, now has room again */

  if (page->nalloced == 0) {
    /* Empty page. Free it. */

    /* Unless it's the only allocated page and we want to keep it */
    if (sl->keep_last_empty && page == sl->slabs && !page->next)
      return;

    slab_avail_remove(sl, page);
    if (page->prev)
      page->prev->next = page->next;
    else
      sl->slabs = page->next;
    if (page->next)
      page->next->prev = page->prev;

#ifdef SLAB_DEBUG
    do_rawlog(LT_TRACE, "Freeing empty page %p of slab(%s)", (void *) page,
              sl->name);
#endif
    if (sl->aligned)
      slab_page_unregister(sl, (uintptr_t) page);
    free(page);
  }
}

/** Destroy a slab and all objects allocated from it.
 *  Any objects allocated from the slab with pointers to
 * objects allocated from outside the slab will NOT be freed.
 * \param sl the slab to destroy.
 */
void
slab_destroy(slab *sl)
{
  struct slab_page *page, *next;
  for (page = sl->slabs; page; page = next) {
    next = page->next;
    free(page);
  }
  free(sl->page_table);
  free(sl);
}

/** Retrieve interesting stats about a slab.
 * \param sl the slab
 */
void
slab_describe(const slab *sl, struct slab_stats *stats)
{
  const struct slab_page *page;

  if (!sl)
    return;

  memset(stats, 0, sizeof(*stats));
  stats->name = sl->name;
  stats->item_size = sl->item_size;
  stats->items_per_page = sl->items_per_page;
  stats->fill_strategy = sl->fill_strategy;
  stats->min_fill = INT_MAX;
  stats->max_fill = 0;

  for (page = sl->slabs; page; page = page->next) {
    double p;
    stats->page_count++;
    stats->allocated += page->nalloced;
    stats->freed += page->nfree;
    if (page->nalloced > stats->max_fill)
      stats->max_fill = page->nalloced;
    if (page->nalloced < stats->min_fill)
      stats->min_fill = page->nalloced;
    p = (double) page->nalloced / (double) sl->items_per_page;
    if (p == 1.0)
      stats->full += 1;
    else if (p > 0.75)
      stats->under100 += 1;
    else if (p > 0.50)
      stats->under75 += 1;
    else if (p > 0.25)
      stats->under50 += 1;
    else
      stats->under25 += 1;
  }
}

/** Return the memory page size */
int
mush_getpagesize(void)
{
#if defined(WIN32)
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  return si.dwPageSize;
#elif defined(HAVE_GETPAGESIZE)
  return getpagesize();
#elif defined(HAVE_SYSCONF)
  return sysconf(_SC_PAGESIZE);
#else
  return 4096;
#endif
}

/** Check that every page of a slab is in its page table and nothing
 * else is. */
static bool
slab_page_table_ok(const struct slab *sl)
{
  const struct slab_page *page;
  size_t n = 0;

  if (!sl->aligned)
    return sl->page_table == NULL;
  for (page = sl->slabs; page; page = page->next, n++) {
    if (!slab_page_known(sl, (uintptr_t) page))
      return false;
  }
  return n == sl->page_table_count;
}

TEST_GROUP(slab_free)
{
  slab *a, *b;
  void *objs[2000];
  void *other, *heap, *hinted;
  static char not_heap[64];
  struct slab_stats before, after;
  int i;

  a = slab_create("test.slab.a", 40);
  b = slab_create("test.slab.b", 40);
  for (i = 0; i < 2000; i++)
    objs[i] = slab_malloc(a, i ? objs[i - 1] : NULL);
  TEST("slab_free.table.1", slab_page_table_ok(a));
  for (i = 0; i < 2000; i += 2)
    slab_free(a, objs[i]);
  TEST("slab_free.table.2", slab_page_table_ok(a));

  /* Frees of pointers that aren't from the slab are refused without
     reading the memory they point into. */
  other = slab_malloc(b, NULL);
  heap = malloc(40);
  slab_describe(a, &before);
  slab_free(a, other);
  slab_free(a, heap);
  slab_free(a, not_heap);
  slab_free(a, (char *) a->slabs); /* A page's own header */
  slab_describe(a, &after);
  TEST("slab_free.stray.1", before.allocated == after.allocated &&
                              before.freed == after.freed &&
                              before.page_count == after.page_count);

  /* Hints from somewhere else are ignored the same way. */
  hinted = slab_malloc(a, heap);
  TEST("slab_free.hint.1", hinted != NULL);
  slab_free(a, hinted);
  hinted = slab_malloc(a, other);
  TEST("slab_free.hint.2", hinted != NULL);
  slab_free(a, hinted);
  free(heap);

  for (i = 1; i < 2000; i += 2)
    slab_free(a, objs[i]);
  slab_describe(a, &after);
  TEST("slab_free.table.3", slab_page_table_ok(a) && after.page_count == 0);
  slab_free(b, other);
  slab_destroy(a);
  slab_destroy(b);
}
