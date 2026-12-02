# Native FFI (`native class`)

cmm can call C. A **body-less** function, or any function in a `native class`,
is implemented in C instead of cmm:

```
native class Gfx;

fn clear(r: Float, g: Float, b: Float);
fn title(s: String) -> String;
```

The compiler emits an *external* prototype with the uniform cmm ABI and no body:

```c
CmmValue Gfx_clear(CmmValue self, CmmValue r, CmmValue g, CmmValue b);
```

Write that function in C (against `runtime/cmm_runtime.h`) and link it. Every
argument and the result is a `CmmValue`; use `v.i` / `v.f` / `v.b` /
`v.s->data` and the constructors `cmm_int`, `cmm_float`, `cmm_bool`, `cmm_str`,
`cmm_new_list()` + `cmm_list_add()`. Static calls on a native class pass
`cmm_empty()` as `self` (no instance is allocated).

Linking: point the compiler at a gcc-like wrapper script with `--cc` (or
`CMMC_CC`) that forwards its arguments and appends your objects/libs:

```sh
#!/bin/sh
exec gcc "$@" mylib.a -lSDL2
```

Memory: values the C side allocates with `cmm_str`/`cmm_new_list` land in the
*caller's* region and are reclaimed with it. Do not keep `CmmValue` pointers
across calls; copy what you need.

## Applying

The change is two small hunks in `bootstrap/cmm.c` (see `bootstrap/ffi.patch`,
made against the pre-"split repos" sources). `cmm-gui/tools/build_compiler.sh`
applies it automatically and builds a patched compiler.
