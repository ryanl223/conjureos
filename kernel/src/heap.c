#include "heap.h"
#include "lib.h"
#include "mm.h"

// A first-fit allocator over one growing region of kernel address space.
// Free blocks sit on a list kept in address order, so that neighbours can be
// joined up again when they are freed.

typedef struct block {
    struct block *next;  // meaningful only while the block is free
    size_t size;         // of the whole block, this header included
} block_t;

#define MIN_BLOCK 32
#define GROW_BY   (1UL << 20)

static block_t *free_list;

static void insert_free(block_t *b) {
    block_t *prev = NULL, *cur = free_list;
    while (cur && cur < b) {
        prev = cur;
        cur = cur->next;
    }
    b->next = cur;
    if (prev) prev->next = b;
    else free_list = b;
    if (cur && (char *)b + b->size == (char *)cur) {
        b->size += cur->size;
        b->next = cur->next;
    }
    if (prev && (char *)prev + prev->size == (char *)b) {
        prev->size += b->size;
        prev->next = b->next;
    }
}

void *kmalloc(size_t size) {
    size_t need = (size + sizeof(block_t) + 15) & ~(size_t)15;
    if (need < MIN_BLOCK) need = MIN_BLOCK;
    for (;;) {
        block_t *prev = NULL;
        for (block_t *b = free_list; b; prev = b, b = b->next) {
            if (b->size < need) continue;
            block_t *after = b->next;
            if (b->size - need >= MIN_BLOCK) {  // hand out the front, keep the rest free
                block_t *rest = (block_t *)((char *)b + need);
                rest->size = b->size - need;
                rest->next = after;
                after = rest;
                b->size = need;
            }
            if (prev) prev->next = after;
            else free_list = after;
            return b + 1;
        }
        size_t grow = need > GROW_BY ? (need + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1) : GROW_BY;
        block_t *fresh = kheap_extend(grow);
        fresh->size = grow;
        insert_free(fresh);
    }
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    memset(p, 0, size);
    return p;
}

void kfree(void *ptr) {
    if (ptr) insert_free((block_t *)ptr - 1);
}

void *krealloc(void *ptr, size_t size) {
    if (!ptr) return kmalloc(size);
    size_t have = ((block_t *)ptr - 1)->size - sizeof(block_t);
    if (size <= have) return ptr;
    void *fresh = kmalloc(size);
    memcpy(fresh, ptr, have);
    kfree(ptr);
    return fresh;
}

char *kstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    return memcpy(kmalloc(n), s, n);
}
