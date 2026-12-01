#pragma once
#include <stddef.h>

// The kernel's general-purpose allocator, for things whose size is not a
// whole number of pages. Running out of memory panics.
void *kmalloc(size_t size);
void *kzalloc(size_t size);  // zeroed
void *krealloc(void *ptr, size_t size);
void kfree(void *ptr);
char *kstrdup(const char *s);
