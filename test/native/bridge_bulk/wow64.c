#include "winemetal_thunks.h"
#include <stddef.h>

_Static_assert(sizeof(void *) == 4 && sizeof(struct unixcall_mtl4_init_null_bindings) == 48, "WoW64 table");
_Static_assert(offsetof(struct unixcall_mtl4_init_null_bindings, textures) == 16, "texture pointer");
_Static_assert(sizeof(struct unixcall_nsobject_release_array) == 16, "WoW64 objects");

static unsigned calls;
static int dispatch(unsigned code, void *args) {
  const struct unixcall_mtl4_init_null_bindings *t = args;
  const struct unixcall_nsobject_release_array *r = args;
  if (code == 222 && t->table == UINT64_MAX && !t->textures.high_part &&
      (uintptr_t)t->textures.ptr == 0xf0000000 && t->texture_count == 24 && t->sampler_count == 16)
    calls++;
  if (code == 223 && !r->objects.high_part && (uintptr_t)r->objects.ptr == 0xf0000000 && r->count == 1)
    calls++;
  return 0;
}

#define WINE_UNIX_CALL dispatch
#include "pe.h"

void _start(void) {
  const uint64_t *array = (const uint64_t *)0xf0000000;
  MTL4ArgumentTable_initNullBindings(UINT64_MAX, 4, 31, array, 24, 5, 16);
  NSObject_releaseArray(array, 1);
  NSObject_releaseArray(array, UINT32_MAX);
  __asm__ volatile ("int $0x80" : : "a"(1), "b"(calls != 2));
}
