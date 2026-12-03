/* code_ds_discard_late.c whose second scene starts with a framebuffer change (sRGB writes on) and a partial
 * depth-stencil Clear as its first use of the depth-stencil. */
#define DSL_MRT 1
#define DSL_NAME "d9mt_ds_discard_late_mrt"
#include "code_ds_discard_late.c"
