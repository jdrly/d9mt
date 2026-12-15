#include "winemetal_thunks.h"
#include <assert.h>
#include <stddef.h>

_Static_assert(sizeof(struct unixcall_mtl4_init_null_bindings) == 48, "table");
_Static_assert(offsetof(struct unixcall_mtl4_init_null_bindings, textures) == 16, "texture pointer");
_Static_assert(sizeof(struct unixcall_nsobject_release_array) == 16, "objects");

typedef void NSObject;
enum { STATUS_SUCCESS, STATUS_UNSUCCESSFUL };
static void _NSObject_release(NSObject **object) { NSObject_release((obj_handle_t)*object); }
static void _MTL4ArgumentTable_setAddress(struct unixcall_mtl4_argtable_setaddress *p) {
  MTL4ArgumentTable_setAddress(p->table, p->gpu_address, p->index);
}
static void _MTL4ArgumentTable_setTexture(struct unixcall_mtl4_argtable_setresource *p) {
  MTL4ArgumentTable_setTexture(p->table, p->gpu_resource_id, p->index);
}
static void _MTL4ArgumentTable_setSamplerState(struct unixcall_mtl4_argtable_setresource *p) {
  MTL4ArgumentTable_setSamplerState(p->table, p->gpu_resource_id, p->index);
}
#include "unix.h"

unsigned table_calls, release_calls;
bool reject;
static int dispatch(unsigned code, void *args) {
  if (code == 222) {
    table_calls++;
    return reject || _MTL4ArgumentTable_initNullBindings(args);
  }
  assert(code == 223);
  release_calls++;
  return reject || _NSObject_releaseArray(args);
}
#define WINE_UNIX_CALL dispatch
#include "pe.h"

void check_bounds(void) {
  struct unixcall_mtl4_init_null_bindings t = { .table = 1 };
  assert(!_MTL4ArgumentTable_initNullBindings(&t));
  t.texture_count = 1;
  assert(_MTL4ArgumentTable_initNullBindings(&t));
  uint64_t id = 1;
  assert(!MTL4ArgumentTable_initNullBindings(0, 0, 0, &id, 1, 0, 0));
  assert(!MTL4ArgumentTable_initNullBindings(1, 1, 32, &id, 1, 0, 0));
  assert(!MTL4ArgumentTable_initNullBindings(1, 0, 0, &id, 25, 0, 0));
  assert(!MTL4ArgumentTable_initNullBindings(1, 0, 0, NULL, 0, 1, 17));
  struct unixcall_nsobject_release_array r = {0};
  assert(!_NSObject_releaseArray(&r));
  r.count = 1;
  assert(_NSObject_releaseArray(&r));
  r.objects.ptr = &id;
  r.count = WMT_RELEASE_CHUNK + 1;
  assert(_NSObject_releaseArray(&r));
  NSObject_releaseArray(NULL, 1);
  NSObject_releaseArray(&id, UINT64_MAX);
  assert(!table_calls && !release_calls);
}
