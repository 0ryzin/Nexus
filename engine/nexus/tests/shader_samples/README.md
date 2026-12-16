# Maxwell shader samples

Real Maxwell (GM20B, Tegra X1) shader programs used as regression tests for NEXUS's shader
compiler. They complement the random-program tests with what a real compiler emits: instruction
combinations, register layouts of texture operands, constant-buffer layouts, attribute use.

- `glsl/`: GLSL sources written for NEXUS (GPL-3.0, like the rest of the engine).
- `dksh/`: the same shaders compiled to Maxwell code by UAM, the shader compiler of the deko3d
  homebrew graphics API (https://github.com/devkitPro/uam, commit
  `5a5afc2bae8b55409ab36ba45be63fcb73f68993`; zlib licence for UAM's own code, MIT for the parts
  imported from Mesa). UAM is built and run only in CI (job `shader-samples`); nothing of it is
  included in NEXUS. Each `.dksh` file is UAM's output for the matching source: a deko3d shader
  module holding the program header, the code and the compiler's constant data.

No commercial game shaders are included: those belong to the games' publishers. Shaders a user's
own games compile at run time can be checked locally with `tools/shader_sample_check` and never
leave the user's computer.
