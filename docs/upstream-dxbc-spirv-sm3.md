# Draft: upstream report for dxbc-spirv (not sent)

State of the patches in `patches/dxbc-spirv/` at the 76236b82 pin:
- `0001`: upstream 26f0221 fixed the write mask applied twice in `crs` and `setp`, so the patch
  keeps only the `crs` `.w` guard: a `.w` mask still asserts upstream.
- `0002`: the report below. Upstream has no equivalent.
- `0003`: 8654bc6 made `if pN`/`breakp pN` loadable but drops the NOT of `if !pN` and aborts on
  `breakp pN`; worth its own short report.
- `0004`: upstream's own f528e1e, one commit after the pin: at 76236b82 ConditionPass folds
  `a && b` to true when `a` and `b` are the same condition.

---

**Title:** sm3: packed I/O declarations assert in dclIoVar

### Several semantics in one I/O register

```
ps_3_0
dcl_texcoord0 v0.xy
dcl_texcoord1 v0.zw      ; legal: "The same output register may be declared
mov oC0, v0              ;  multiple times, each time with a unique write mask"
```

`IoMap::dclIoVar` asserts `!foundExisting` on the second declaration of a
register (and on a second declaration of a semantic), for PS inputs, VS
inputs and VS outputs. The declaration's write mask is ignored entirely.
The ps_3_0 `dcl_usage` documentation has the packed example
(`dcl_normal v0.xyz` + `dcl_blendweight v0.w`, `dcl_texcoord1 v1.y` +
`dcl_texcoord0 v1.zw`) and states that a mask selects components of the
semantic at the same positions.

**Fix (0002):**
- Each semantic of a packed register gets its own variable (location from
  its semantic, as before) and keeps the declaration's component mask;
  `emitLoad`, `emitStore` and the relative-addressing switch functions pick
  the variable per component. A component no mask covers belongs to the
  nearest declaration below it, else above it, so a read past a declared
  mask still gets data (DXVK's dxso reads all four components of a PS
  input for the same reason).
- A semantic declared again (another mask of the same register, or another
  register), a special register declared twice, and an undeclared register
  whose implicit semantic (`determineSemanticForRegister`) is already
  declared map to the variable declared first instead of asserting.
- A point size output packed into a register's `.w` is flushed from that
  component.
- Registers with one declaration are converted exactly as before (IR
  byte-identical).

For comparison: wined3d links SM3 VS outputs to PS inputs per component
with the masks (`ps_in[r].zw = vs_out[o].zw`), which is the model the
patch follows. DXVK 2.x's dxso stored every element's full vec4 into the
register, so with packing the last declaration overwrote the others, and
it moved masked VS outputs to the front of the varying (`o1.zw` became
`out.xy`) while PS inputs kept their positions.

### Testing

In d9mt, on an Apple GPU through the whole driver (d3d9.dll + AIR backend):
2041 rendered cases compared against a scalar model of the D3D9 semantics
(every crs/setp write mask, VS and PS, source modifiers and swizzles,
saturate, `_pp`, predication incl. `!p0` and replicate swizzles, IEEE and
legacy multiplies; packed PS inputs, VS outputs and VS inputs incl.
relative addressing): all match, and the 419 of them that use masks the
unpatched converter handles match on the unpatched build as well. Every
crs of 4 generated corpora (8290 shaders) gives bit-identical results to
the same shader with the crs expanded to mul/mul/add. 13156 generated and
test shaders: no aborts (464 before), and the 11487 without these
patterns give byte-identical IR, AIR and reflection.

---

Note for whoever sends it: the d9mt side (vertex input signature: one
attribute per semantic) is in `driver/d3d9/d3d9_shader_analysis.cpp`. d9mt's front end is extracted
from DXVK's d3d9 (3.0), so DXVK most likely needs the same one-line change
if it adopts 0002: check its D3D9ShaderAnalysis::HandleDcl first.
