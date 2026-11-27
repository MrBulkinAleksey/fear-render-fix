# Third-party code

- `reshadefx/`: ReShade's effect compiler (preprocessor, parser, SPIR-V code generation) from
  https://github.com/crosire/reshade at the commit in `reshadefx/VERSION`, BSD 3-clause (`reshadefx/LICENSE.md`).
  Two changes, both in `effect_preprocessor.cpp`: it includes `<share.h>` on Windows (MinGW declares `SH_DENYWR`
  there), and it turns `\` in `#include` names into `/` and normalizes the path, so a file
  included under two spellings counts once for `#pragma once` on any system. Built as C++17, as ReShade builds it.
- `spirv/`: `spirv.hpp` and `GLSL.std.450.h` from KhronosGroup/SPIRV-Headers (`spirv/LICENSE`).
- `stb/stb_image.h`: Sean Barrett's image loader, public domain or MIT (see the end of the file).

No effect files are kept here: the effects runtime compiles the user's own `.fx` files at run time.
