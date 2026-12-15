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

/** A struct that represents one page's worth of objects.
 * Objects are handed out from the free list first, and otherwise from
 * the part of the page that has never been used, which starts at object
 * number carved. A new page is not touched beyond this header until its
 * objects are used.
 */
struct slab_page {
  struct slab_page_list
    *freelist; /**< Pointer to list of objects freed back to the page */
  struct slab_page *avail_next; /**< Next page with free objects */
  struct slab_page *avail_prev; /**< Previous page with free objects */
  uint16_t nalloced; /**< Number of objects allocated from this page */
  uint16_t carved;   /**< Number of objects ever handed out from this page,
                        so the first never used object */
};

/* The header used to be 32 bytes, which a 40 byte object needs to fit
   101 to a 4k page. Keep it there. */
typedef char slab_page_header_size_check[sizeof(struct slab_page) <= 32 ? 1
                                                                        : -1];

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
  struct slab_page *avail; /**< Head of the list of pages that have at
                              least one free object. */
  uintptr_t page_mask;     /**< Mask that turns the address of an object
                              into the address of its page. */
  bool aligned;            /**< True as long as every page is aligned on
                              a multiple of the page size, which lets the
                              page of an object be found by masking its
                              address and looking it up in page_table
                              instead of searching. */
  int page_shift;          /**< log2 of the page size */
  uintptr_t *page_table;   /**< Hash table of the addresses of all of this
                              slab's pages, open addressing with linear
                              probing. 0 marks an empty slot. A masked
                              address is only used as a page once it is
                              found here. It is also the list of pages for
                              anything that has to visit every page. */
  size_t page_table_size;  /**< Number of slots, 0 or a power of two */
  size_t page_table_count; /**< Number of pages in page_table */
};

/** Turn on to fill objects that were never used before with 0xA5 when
 * they are handed out, in place of zeroing them, to catch code that
 * expects every object from a slab to be zeroed. An object that was
 * freed and is handed out again is never zeroed. */
/* #define SLAB_POISON */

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
  if (!sl)
    return NULL;
  pgsize = mush_getpagesize();
  /* Start the objects 16-byte aligned */
  offset = (sizeof(struct slab_page) + 15) & ~(size_t) 15;
  sl->data_offset = offset;
  mush_strncpy(sl->name, name, 64);
  sl->fill_strategy = 1;
  sl->keep_last_empty = 0;
  sl->hintless_threshold = 0;
  sl->avail = NULL;
  /* The page size is a power of two, so this clears the offset bits */
  sl->page_mask = -(uintptr_t) pgsize;
  sl->aligned = true;
  for (sl->page_shift = 0; ((size_t) 1 << sl->page_shift) < pgsize;
       sl->page_shift++)
    ;
  sl->page_table = NULL;
  sl->page_table_size = 0;
  sl->page_table_count = 0;
  if (item_size < sizeof(void *))
    item_size = sizeof(void *);
  /* Round up to a multiple of the size of a pointer, so objects after the
     first are aligned for one */
  item_size = (item_size + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
  sl->item_size = item_size;
  sl->items_per_page = (pgsize - offset) / item_size;
  if (sl->items_per_page > UINT16_MAX)
    sl->items_per_page = UINT16_MAX;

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

/** Number of objects a page can still hand out. */
static int
slab_page_nfree(const struct slab *sl, const struct slab_page *sp)
{
  return sl->items_per_page - sp->nalloced;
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

/** Add a page to a slab's page table, growing it to keep it at most
 * half full.
 * \return false if memory for the table couldn't be allocated.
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
 * Only the page's header is written.
 * \param sl Allocator to create the page for.
 * \return new page, or NULL
 */
static struct slab_page *
slab_alloc_page(struct slab *sl)
{
  struct slab_page *sp;
  uint8_t *page = NULL;
  int pgsize;

  pgsize = mush_getpagesize();

#ifdef HAVE_POSIX_MEMALIGN
  {
    /* Used to use valloc() here, but on some systems, memory returned by
       valloc() can't be passed to free(). Those same systems probably won't
       have posix_memalign. Deal.
     */
    int n = posix_memalign((void **) &page, pgsize, pgsize);
    if (n != 0) {
      do_rawlog(LT_ERR, "Unable to allocate %d bytes via posix_memalign: %s",
                pgsize, strerror(n));
      page = malloc(pgsize);
    }
  }
#else
  page = malloc(pgsize);
#endif
  if (!page)
    return NULL;
  if (!slab_page_register(sl, (uintptr_t) page)) {
    free(page);
    return NULL;
  }
  if ((uintptr_t) page & ~sl->page_mask) {
    /* Not aligned on a page boundary, so objects can no longer be mapped
       to their page by address. Fall back to searching the pages. */
    sl->aligned = false;
  }

  sp = (struct slab_page *) page;
  sp->nalloced = 0;
  sp->carved = 0;
  sp->freelist = NULL;
  slab_avail_push(sl, sp);
#ifdef SLAB_DEBUG
  do_rawlog(LT_TRACE,
            "Allocating page starting at %p for slab(%s).\n\tFirst "
            "object at %p, last object at %p",
            (void *) sp, sl->name, (void *) (page + sl->data_offset),
            (void *) (page + sl->data_offset +
                      (sl->items_per_page - 1) * sl->item_size));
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

  if (where->freelist) {
    obj = where->freelist;
    where->freelist = obj->next;
  } else if (where->carved < sl->items_per_page) {
    obj = (struct slab_page_list *) ((uint8_t *) where + sl->data_offset +
                                     where->carved * sl->item_size);
    where->carved += 1;
    /* A new page used to be zeroed as a whole. Zero each object as it is
       first handed out instead, so callers see what they always saw. */
#ifdef SLAB_POISON
    memset(obj, 0xA5, sl->item_size);
#else
    memset(obj, 0, sl->item_size);
#endif
  } else
    return NULL;

  where->nalloced += 1;
  if (where->nalloced == sl->items_per_page)
    slab_avail_remove(sl, where);

  return obj;
}

/** Is a pointer one of the objects a page has handed out?
 * \param sl the allocator the page belongs to.
 * \param page the page.
 * \param obj the pointer.
 * \return true if obj is the start of an object of the page that has
 * been handed out at least once.
 */
static bool
slab_obj_on_page(const struct slab *sl, const struct slab_page *page,
                 const void *obj)
{
  uintptr_t first = (uintptr_t) page + sl->data_offset;
  uintptr_t off;

  if ((uintptr_t) obj < first)
    return false;
  off = (uintptr_t) obj - first;
  return off < (uintptr_t) page->carved * sl->item_size &&
         off % sl->item_size == 0;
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
  size_t i;

  if (sl->aligned) {
    /* Every page of the slab is in page_table, so if the masked address
       isn't there, obj isn't from this slab and nothing at that address
       may be read. */
    uintptr_t addr = (uintptr_t) obj & sl->page_mask;
    if (!slab_page_known(sl, addr))
      return NULL;
    page = (struct slab_page *) addr;
    return slab_obj_on_page(sl, page, obj) ? page : NULL;
  }

  for (i = 0; i < sl->page_table_size; i++) {
    uintptr_t addr = sl->page_table[i];
    if (addr && (uintptr_t) obj > addr &&
        (uintptr_t) obj < addr + (uintptr_t) (~sl->page_mask + 1)) {
      page = (struct slab_page *) addr;
      return slab_obj_on_page(sl, page, obj) ? page : NULL;
    }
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
      if (page && slab_page_nfree(sl, page) > 0)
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
      int nfree = slab_page_nfree(sl, page);
      if (nfree > sl->hintless_threshold && sl->fill_strategy)
        /* First fit */
        return slab_alloc_obj(sl, page);
      else if (nfree > sl->hintless_threshold) {
        /* Best fit */
        if (nfree < best_free) {
          best_free = nfree;
          best = page;
          if (nfree == sl->hintless_threshold + 1)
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
       page the hint is on. Use it if there's space, otherwise find a
       page the normal way. */
    struct slab_page *page = slab_find_page(sl, hint);
    if (page && slab_page_nfree(sl, page) > 0)
      return slab_alloc_obj(sl, page);
#ifdef SLAB_DEBUG
    if (!page)
      do_rawlog(LT_TRACE, "page hint %p not found in slab(%s)", (void *) hint,
                sl->name);
#endif
    return slab_malloc(sl, NULL);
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
  assert(page->nalloced > 0 && page->nalloced <= page->carved &&
         page->carved <= sl->items_per_page);
#endif
  item->next = page->freelist;
  page->freelist = item;
  page->nalloced -= 1;
  if (page->nalloced == sl->items_per_page - 1)
    slab_avail_push(sl, page); /* Was full, now has room again */

  if (page->nalloced == 0) {
    /* Empty page. Free it. */

    /* Unless it's the only allocated page and we want to keep it. Then
       it starts over as if new. */
    if (sl->keep_last_empty && sl->page_table_count == 1) {
      page->freelist = NULL;
      page->carved = 0;
      return;
    }

    slab_avail_remove(sl, page);
    slab_page_unregister(sl, (uintptr_t) page);
#ifdef SLAB_DEBUG
    do_rawlog(LT_TRACE, "Freeing empty page %p of slab(%s)", (void *) page,
              sl->name);
#endif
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
  size_t i;

  for (i = 0; i < sl->page_table_size; i++) {
    if (sl->page_table[i])
      free((void *) sl->page_table[i]);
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
  size_t i;

  if (!sl)
    return;

  memset(stats, 0, sizeof(*stats));
  stats->name = sl->name;
  stats->item_size = sl->item_size;
  stats->items_per_page = sl->items_per_page;
  stats->fill_strategy = sl->fill_strategy;
  stats->min_fill = INT_MAX;
  stats->max_fill = 0;

  for (i = 0; i < sl->page_table_size; i++) {
    const struct slab_page *page;
    double p;

    if (!sl->page_table[i])
      continue;
    page = (const struct slab_page *) sl->page_table[i];
    stats->page_count++;
    stats->allocated += page->nalloced;
    stats->freed += slab_page_nfree(sl, page);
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

/** Check a slab against the pointers its caller holds: the counts are
 * right, every pointer is the start of an object inside a page of the
 * slab, and no pointer is held twice. */
static bool
slab_check_live(const struct slab *sl, void **live, int nlive)
{
  struct slab_stats st;
  size_t i, pages = 0;
  int n, m;

  for (i = 0; i < sl->page_table_size; i++) {
    if (sl->page_table[i])
      pages++;
  }
  if (pages != sl->page_table_count)
    return false;
  slab_describe(sl, &st);
  if (st.allocated != nlive || (size_t) st.page_count != pages)
    return false;
  for (n = 0; n < nlive; n++) {
    if ((uintptr_t) live[n] % sizeof(void *) != 0 ||
        slab_find_page(sl, live[n]) == NULL)
      return false;
    for (m = n + 1; m < nlive; m++) {
      if (live[n] == live[m])
        return false;
    }
  }
  return true;
}

/** Run one slab through filling, freeing and refilling pages. */
static void
slab_exercise(slab *sl, const char *name, int *success, int *failure)
{
  void **live;
  int nlive = 0, ipp = sl->items_per_page, i, before;
  /* At most this many objects are live at once. 1400 spans several
     pages at 4k and 16k; a page larger than that holds more objects. */
  int cap = ipp + 1 > 1400 ? ipp + 1 : 1400;
  struct slab_page *first;
  char tname[80];

  live = mush_calloc(cap, sizeof *live, "test.slab.live");
  snprintf(tname, sizeof tname, "%s.alloc", name);
  TEST(tname, live != NULL);
  if (!live)
    return;

  /* Fill exactly one page */
  for (i = 0; i < ipp; i++)
    live[nlive++] = slab_malloc(sl, NULL);
  first = slab_find_page(sl, live[0]);
  snprintf(tname, sizeof tname, "%s.fill", name);
  TEST(tname, slab_check_live(sl, live, nlive) && sl->page_table_count == 1 &&
                first && first->carved == ipp && first->nalloced == ipp);

  /* Free every third object, then take as many again: they come back
     from the free list, on the same page. */
  for (i = 0, before = nlive, nlive = 0; i < before; i++) {
    if (i % 3)
      live[nlive++] = live[i];
    else
      slab_free(sl, live[i]);
  }
  snprintf(tname, sizeof tname, "%s.free", name);
  TEST(tname, slab_check_live(sl, live, nlive) &&
                first->nalloced == nlive && first->carved == ipp);
  while (nlive < ipp)
    live[nlive++] = slab_malloc(sl, NULL);
  snprintf(tname, sizeof tname, "%s.refill", name);
  TEST(tname, slab_check_live(sl, live, nlive) && sl->page_table_count == 1 &&
                first->nalloced == ipp);

  /* One more starts a second page, which has handed out only one */
  live[nlive++] = slab_malloc(sl, NULL);
  snprintf(tname, sizeof tname, "%s.newpage", name);
  TEST(tname, slab_check_live(sl, live, nlive) && sl->page_table_count == 2 &&
                slab_find_page(sl, live[nlive - 1])->carved == 1);

  /* Mixed frees and allocations over several pages */
  for (i = 0; i < 4000; i++) {
    if (nlive > 0 && (i % 7 == 3 || nlive >= cap)) {
      int k = (i * 37) % nlive;
      slab_free(sl, live[k]);
      live[k] = live[--nlive];
    } else {
      void *hint = nlive ? live[(i * 11) % nlive] : NULL;
      live[nlive++] = slab_malloc(sl, hint);
    }
  }
  snprintf(tname, sizeof tname, "%s.mixed", name);
  TEST(tname, slab_check_live(sl, live, nlive));

  /* Emptied pages are released */
  while (nlive > 0)
    slab_free(sl, live[--nlive]);
  snprintf(tname, sizeof tname, "%s.empty", name);
  TEST(tname, slab_check_live(sl, live, 0) && sl->page_table_count == 0);
  mush_free(live, "test.slab.live");
}

/** Frees and hints of pointers that aren't objects of the slab are
 * refused without reading the memory they point into. */
static void
slab_strays(slab *a, slab *b, const char *name, int *success, int *failure)
{
  void *mine, *other, *heap, *hinted;
  static char not_heap[64];
  struct slab_stats before, after;
  char tname[80];

  mine = slab_malloc(a, NULL);
  other = slab_malloc(b, NULL);
  heap = malloc(40);
  slab_describe(a, &before);
  slab_free(a, other);
  slab_free(a, heap);
  slab_free(a, not_heap);
  slab_free(a, (char *) mine - a->data_offset); /* A page's own header */
  slab_free(a, (char *) mine + 8);              /* Inside an object */
  slab_free(a, (char *) mine + a->item_size);   /* Never handed out */
  slab_describe(a, &after);
  snprintf(tname, sizeof tname, "%s.stray", name);
  TEST(tname, before.allocated == after.allocated &&
                before.freed == after.freed &&
                before.page_count == after.page_count);

  hinted = slab_malloc(a, heap);
  snprintf(tname, sizeof tname, "%s.hint.1", name);
  TEST(tname, hinted != NULL);
  slab_free(a, hinted);
  hinted = slab_malloc(a, other);
  snprintf(tname, sizeof tname, "%s.hint.2", name);
  TEST(tname, hinted != NULL);
  slab_free(a, hinted);
  free(heap);
  slab_free(a, mine);
  slab_free(b, other);
  slab_describe(a, &after);
  snprintf(tname, sizeof tname, "%s.released", name);
  TEST(tname, after.page_count == 0);
}

TEST_GROUP(slab_free)
{
  slab *a, *b;
  uintptr_t pgsize = mush_getpagesize();

  TEST("slab_free.header", sizeof(struct slab_page) <= 32);

  a = slab_create("test.slab.a", 40);
  b = slab_create("test.slab.b", 40);
  TEST("slab_free.mask", a->page_mask == ~(pgsize - 1));
  TEST("slab_free.offset", a->data_offset % 16 == 0 &&
                             (size_t) a->data_offset >= sizeof(struct slab_page));
#ifndef SLAB_POISON
  {
    /* An object is zero the first time it is handed out, even when its
       page is made of memory that was used before. */
    unsigned char *z = slab_malloc(a, NULL);
    bool zero = z != NULL;
    int n;
    if (z) {
      memset(z, 0xFF, a->item_size);
      slab_free(a, z); /* The page is empty now and goes back to malloc */
      z = slab_malloc(a, NULL);
      for (n = 0; z && n < a->item_size; n++)
        if (z[n])
          zero = false;
      slab_free(a, z);
    }
    TEST("slab_free.zeroed", zero);
  }
#endif
  slab_exercise(a, "slab_free.aligned", success, failure);
  slab_strays(a, b, "slab_free.aligned", success, failure);

  /* The same with pages found by searching, as when posix_memalign()
     is missing */
  a->aligned = false;
  b->aligned = false;
  slab_exercise(a, "slab_free.unaligned", success, failure);
  slab_strays(a, b, "slab_free.unaligned", success, failure);
  slab_destroy(a);
  slab_destroy(b);

  /* Best fit takes the other paths through slab_malloc() */
  a = slab_create("test.slab.d", 40);
  slab_set_opt(a, SLAB_ALLOC_BEST_FIT, 1);
  slab_exercise(a, "slab_free.bestfit", success, failure);
  slab_destroy(a);
  /* A slab told to keep a page keeps its only page when it empties, and
     the page starts over */
  a = slab_create("test.slab.e", 40);
  slab_set_opt(a, SLAB_ALWAYS_KEEP_A_PAGE, 1);
  {
    void *p = slab_malloc(a, NULL);
    void *q;
    slab_free(a, p);
    TEST("slab_free.keep.1", a->page_table_count == 1 && a->avail &&
                               a->avail->carved == 0 && a->avail->nalloced == 0);
    q = slab_malloc(a, NULL);
    TEST("slab_free.keep.2", q == p && a->page_table_count == 1);
    slab_free(a, q);
  }
  slab_destroy(a);
  /* Odd sizes round up to a multiple of a pointer */
  a = slab_create("test.slab.c", 9);
  TEST("slab_free.roundup", a->item_size == 2 * sizeof(void *));
  slab_exercise(a, "slab_free.small", success, failure);
  slab_destroy(a);
}
