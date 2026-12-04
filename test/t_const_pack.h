/* Shared by the constant upload programs (test/code_const_pack*.c): SM3 shaders built token by
 * token whose output colour says which values a draw's constant buffers held, and the expected
 * colour of each draw.
 *
 * Every draw puts its own values into the first and the last register its vertex and pixel
 * shader read, and zeros into the registers between them, which the shaders read too:
 *   red   = 16 * (VS first register).x + (VS last register).y   (in 1/255 steps)
 *   green = 16 * the pixel shader's bools b0..b3 (spec data, not a constant buffer)
 *   blue  = 16 * (PS first register).z + (PS last register).w
 * The nibbles are 1..15 and differ from the neighbouring draws', so a register read from the
 * wrong place (an upload bound at a wrong offset, one register short so the next draw's upload
 * overwrote its last register, a middle register that isn't zero) changes the pixel. Values are
 * whole multiples of 1/255, exact in an 8-bit target. */
#include "t_xfer.h"

enum { RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_ADDR = 3, RT_OUTPUT = 6, RT_COLOROUT = 8,
       RT_CONSTBOOL = 14 };
enum { SW_XYZW = 0xe4, SW_X = 0x00, SW_Y = 0x55, SW_Z = 0xaa, SW_W = 0xff };

typedef struct {
  DWORD t[1024];
  int n;
} CpShader;

static inline void cp_emit(CpShader *s, DWORD d) {
  if (s->n >= 1024) { printf("FAIL shader too long\n"); ExitProcess(2); }
  s->t[s->n++] = d;
}
static inline DWORD cp_reg(int type, int num) {
  return 0x80000000u | ((DWORD)(type & 7) << 28) | ((DWORD)(type >> 3) << 11) | (DWORD)num;
}
static inline DWORD cp_dst(int type, int num, int mask) { return cp_reg(type, num) | ((DWORD)mask << 16); }
static inline DWORD cp_src(int type, int num, int swz) { return cp_reg(type, num) | ((DWORD)swz << 16); }
/* op with its operand count (the instruction length of SM2 and later) */
static inline void cp_op(CpShader *s, DWORD opcode, int operands) { cp_emit(s, opcode | ((DWORD)operands << 24)); }

#define CP_MOV   0x01u
#define CP_ADD   0x02u
#define CP_DCL   0x1fu
#define CP_IF    0x28u
#define CP_ENDIF 0x2bu
#define CP_MOVA  0x2eu
#define CP_DEF   0x51u

static inline void cp_dcl(CpShader *s, DWORD usage, int type, int num) {
  cp_op(s, CP_DCL, 2);
  cp_emit(s, 0x80000000u | usage);
  cp_emit(s, cp_dst(type, num, 0xf));
}
static inline void cp_def(CpShader *s, int reg, float x, float y, float z, float w) {
  union { float f; DWORD d; } u;
  cp_op(s, CP_DEF, 5);
  cp_emit(s, cp_dst(RT_CONST, reg, 0xf));
  u.f = x; cp_emit(s, u.d);
  u.f = y; cp_emit(s, u.d);
  u.f = z; cp_emit(s, u.d);
  u.f = w; cp_emit(s, u.d);
}
static inline void cp_end(CpShader *s) { cp_emit(s, 0x0000ffffu); }

/* vs_3_0 over registers regs[0..n-1] (ascending): o0 = position, o1 = red in every component. */
static inline void cp_vs_static(CpShader *s, const int *regs, int n) {
  s->n = 0;
  cp_emit(s, 0xfffe0300u);
  cp_dcl(s, 0u, RT_INPUT, 0);         /* dcl_position v0 */
  cp_dcl(s, 0u, RT_OUTPUT, 0);        /* dcl_position o0 */
  cp_dcl(s, 10u, RT_OUTPUT, 1);       /* dcl_color o1 */
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_OUTPUT, 0, 0xf)); cp_emit(s, cp_src(RT_INPUT, 0, SW_XYZW));
  /* add r0.x, c<first>.x, c<last>.y */
  cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 0, 0x1));
  cp_emit(s, cp_src(RT_CONST, regs[0], SW_X)); cp_emit(s, cp_src(RT_CONST, regs[n - 1], SW_Y));
  for (int i = 1; i < n - 1; i++) {   /* add r0.x, r0.x, c<middle>.x */
    cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 0, 0x1));
    cp_emit(s, cp_src(RT_TEMP, 0, SW_X)); cp_emit(s, cp_src(RT_CONST, regs[i], SW_X));
  }
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_OUTPUT, 1, 0xf)); cp_emit(s, cp_src(RT_TEMP, 0, SW_X));
  cp_end(s);
}

/* vs_3_0 with relative addressing (the dynamically indexed constant buffer): a0.x = c1.x, then
 * red = c[a0.x].x + c[a0.x + 1].x + c0.y. c1.x = 255 reads c255, the last register uploaded, and
 * c256, past it: d9mt clamps the index to the uploaded count, whose spare register is zero. */
static inline void cp_vs_relative(CpShader *s) {
  s->n = 0;
  cp_emit(s, 0xfffe0300u);
  cp_dcl(s, 0u, RT_INPUT, 0);
  cp_dcl(s, 0u, RT_OUTPUT, 0);
  cp_dcl(s, 10u, RT_OUTPUT, 1);
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_OUTPUT, 0, 0xf)); cp_emit(s, cp_src(RT_INPUT, 0, SW_XYZW));
  cp_op(s, CP_MOVA, 2); cp_emit(s, cp_dst(RT_ADDR, 0, 0x1)); cp_emit(s, cp_src(RT_CONST, 1, SW_X));
  /* mov r0, c0[a0.x] */
  cp_op(s, CP_MOV, 3); cp_emit(s, cp_dst(RT_TEMP, 0, 0xf));
  cp_emit(s, cp_src(RT_CONST, 0, SW_XYZW) | 0x2000u); cp_emit(s, cp_src(RT_ADDR, 0, SW_X));
  /* add r0.x, r0.x, c1[a0.x].x */
  cp_op(s, CP_ADD, 4); cp_emit(s, cp_dst(RT_TEMP, 0, 0x1)); cp_emit(s, cp_src(RT_TEMP, 0, SW_X));
  cp_emit(s, cp_src(RT_CONST, 1, SW_X) | 0x2000u); cp_emit(s, cp_src(RT_ADDR, 0, SW_X));
  /* add r0.x, r0.x, c0.y */
  cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 0, 0x1));
  cp_emit(s, cp_src(RT_TEMP, 0, SW_X)); cp_emit(s, cp_src(RT_CONST, 0, SW_Y));
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_OUTPUT, 1, 0xf)); cp_emit(s, cp_src(RT_TEMP, 0, SW_X));
  cp_end(s);
}

/* vs_3_0 that mixes addressing modes: a0.x = c0.w (0), red = c0.x + c[a0.x].y + c16.x. c0 and
 * c16 are read without relative addressing, so the upload must reach c16 whatever the highest
 * register the program set; the program never sets c16, which must read as 0. */
static inline void cp_vs_mixed(CpShader *s) {
  s->n = 0;
  cp_emit(s, 0xfffe0300u);
  cp_dcl(s, 0u, RT_INPUT, 0);
  cp_dcl(s, 0u, RT_OUTPUT, 0);
  cp_dcl(s, 10u, RT_OUTPUT, 1);
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_OUTPUT, 0, 0xf)); cp_emit(s, cp_src(RT_INPUT, 0, SW_XYZW));
  cp_op(s, CP_MOVA, 2); cp_emit(s, cp_dst(RT_ADDR, 0, 0x1)); cp_emit(s, cp_src(RT_CONST, 0, SW_W));
  /* mov r0, c0[a0.x] */
  cp_op(s, CP_MOV, 3); cp_emit(s, cp_dst(RT_TEMP, 0, 0xf));
  cp_emit(s, cp_src(RT_CONST, 0, SW_XYZW) | 0x2000u); cp_emit(s, cp_src(RT_ADDR, 0, SW_X));
  /* add r0.x, c0.x, r0.y */
  cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 0, 0x1));
  cp_emit(s, cp_src(RT_CONST, 0, SW_X)); cp_emit(s, cp_src(RT_TEMP, 0, SW_Y));
  /* add r0.x, r0.x, c16.x */
  cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 0, 0x1));
  cp_emit(s, cp_src(RT_TEMP, 0, SW_X)); cp_emit(s, cp_src(RT_CONST, 16, SW_X));
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_OUTPUT, 1, 0xf)); cp_emit(s, cp_src(RT_TEMP, 0, SW_X));
  cp_end(s);
}

/* The pixel shader's bool weights and its (0, 0, 0, 1), defined in the shader itself. Below c223,
 * so a shader whose last register is c223 still has it last in its buffer. */
#define CP_PS_DEF0 212

/* ps_3_0 over registers regs[0..n-1] (ascending, none in CP_PS_DEF0..+4): red from v0 (the
 * vertex shader's), green from b0..b3, blue from the first and last register. */
static inline void cp_ps(CpShader *s, const int *regs, int n) {
  s->n = 0;
  cp_emit(s, 0xffff0300u);
  for (int b = 0; b < 4; b++)
    cp_def(s, CP_PS_DEF0 + b, 0.0f, (float)(16 << b) / 255.0f, 0.0f, 0.0f);
  cp_def(s, CP_PS_DEF0 + 4, 0.0f, 0.0f, 0.0f, 1.0f);
  cp_dcl(s, 10u, RT_INPUT, 0);        /* dcl_color v0 */
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_TEMP, 1, 0xf)); cp_emit(s, cp_src(RT_CONST, CP_PS_DEF0 + 4, SW_XYZW));
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_TEMP, 1, 0x1)); cp_emit(s, cp_src(RT_INPUT, 0, SW_X));
  /* add r1.z, c<first>.z, c<last>.w */
  cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 1, 0x4));
  cp_emit(s, cp_src(RT_CONST, regs[0], SW_Z)); cp_emit(s, cp_src(RT_CONST, regs[n - 1], SW_W));
  for (int i = 1; i < n - 1; i++) {
    cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 1, 0x4));
    cp_emit(s, cp_src(RT_TEMP, 1, SW_Z)); cp_emit(s, cp_src(RT_CONST, regs[i], SW_Z));
  }
  for (int b = 0; b < 4; b++) {       /* if b<b>: add r1.y, r1.y, c<def b>.y */
    cp_op(s, CP_IF, 1); cp_emit(s, cp_src(RT_CONSTBOOL, b, SW_XYZW));
    cp_op(s, CP_ADD, 3); cp_emit(s, cp_dst(RT_TEMP, 1, 0x2));
    cp_emit(s, cp_src(RT_TEMP, 1, SW_Y)); cp_emit(s, cp_src(RT_CONST, CP_PS_DEF0 + b, SW_Y));
    cp_op(s, CP_ENDIF, 0);
  }
  cp_op(s, CP_MOV, 2); cp_emit(s, cp_dst(RT_COLOROUT, 0, 0xf)); cp_emit(s, cp_src(RT_TEMP, 1, SW_XYZW));
  cp_end(s);
}

/* regs = first, first+1, ..., first+n-2, last */
static inline int cp_regs(int *regs, int first, int n, int last) {
  for (int i = 0; i < n - 1; i++)
    regs[i] = first + i;
  regs[n - 1] = last;
  return n;
}

static inline int cp_nibble(int i, int mul, int add) { return 1 + (i * mul + add) % 15; }

/* A draw's values: the nibbles of red and blue and the bools. */
typedef struct {
  int rHi, rLo, bHi, bLo, bools;
} CpValues;

static inline CpValues cp_values(int i) {
  CpValues v;
  v.rHi = cp_nibble(i, 7, 0);
  v.rLo = cp_nibble(i, 11, 3);
  v.bHi = cp_nibble(i, 5, 2);
  v.bLo = cp_nibble(i, 13, 7);
  v.bools = 1 + (i * 3 + 1) % 15;
  return v;
}

static inline DWORD cp_expected(CpValues v) {
  return 0xff000000u | (DWORD)(16 * v.rHi + v.rLo) << 16 | (DWORD)(16 * v.bools) << 8
       | (DWORD)(16 * v.bHi + v.bLo);
}

/* Sets the static VS's registers regs[0..n-1]: first .x = rHi, last .y = rLo, the rest zero. */
static inline void cp_set_vs(const int *regs, int n, CpValues v) {
  for (int i = 0; i < n; i++) {
    float c[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (i == 0)     c[0] = 16.0f * (float)v.rHi / 255.0f;
    if (i == n - 1) c[1] = (float)v.rLo / 255.0f;
    X_CHECK(IDirect3DDevice9_SetVertexShaderConstantF(x_dev, regs[i], c, 1));
  }
}

/* The same for the pixel shader (first .z = bHi, last .w = bLo) and its bools. */
static inline void cp_set_ps(const int *regs, int n, CpValues v) {
  for (int i = 0; i < n; i++) {
    float c[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (i == 0)     c[2] = 16.0f * (float)v.bHi / 255.0f;
    if (i == n - 1) c[3] = (float)v.bLo / 255.0f;
    X_CHECK(IDirect3DDevice9_SetPixelShaderConstantF(x_dev, regs[i], c, 1));
  }
  BOOL b[4];
  for (int k = 0; k < 4; k++)
    b[k] = (v.bools >> k) & 1;
  X_CHECK(IDirect3DDevice9_SetPixelShaderConstantB(x_dev, 0, b, 4));
}

/* The grid: cells of 80x80 pixels over the 640x480 back buffer, draw i in cell i. */
#define CP_COLS 8
#define CP_ROWS 6

static inline void cp_cell_quad(int i) {
  const int cx = i % CP_COLS, cy = i / CP_COLS;
  const float w = 2.0f / CP_COLS, h = 2.0f / CP_ROWS;
  const float x0 = -1.0f + cx * w, y1 = 1.0f - cy * h;
  x_draw(NULL, x0 + 0.1f * w, y1 - 0.9f * h, x0 + 0.9f * w, y1 - 0.1f * h);
}

static inline void cp_expect_cell(const char *what, const XReadback *r, int i, DWORD want) {
  char buf[160];
  snprintf(buf, sizeof(buf), "%s, draw %d", what, i);
  x_expect(buf, r, (UINT)((i % CP_COLS) * 80 + 40), (UINT)((i / CP_COLS) * 80 + 40), want, 0x00ffffffu);
}
