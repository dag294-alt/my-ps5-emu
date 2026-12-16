# my-ps5-emu

A native-Metal PS5 emulator / native converter for Apple Silicon, in research
development.

- Guest RDNA2 shaders are translated directly to Metal Shading Language.
  No Vulkan, no MoltenVK, no SPIR-V, no SPIRV-Cross, and no Wine anywhere
  in the graphics stack.
- NGG primitive shaders run as Metal mesh pipelines.
- Guest x86-64 code runs natively on ARM64 through the CPU backend in
  `third_party/bbcpu` (see Licenses and credits). The arm64 build uses
  no Rosetta; a Rosetta executor remains in the tree for x86_64 hosts.

The direct RDNA2-to-MSL Metal path is the original work in this project.
The CPU backend is imported, and is credited below rather than claimed.

## Current state (honest, Dec 2026)

The bring-up title reaches the intro: boot, CPU execution, geometry, and
mesh rendering work. The lighting chain is still in progress and the
presented frame does not yet show the scene. This is a research emulator,
not a playable one yet.

Progress is measured with pre-registered readings, known-answer gate
tests, and A/B runs. Defects are named, dated, and retired only on
measured evidence.

## Clean-room

The original parts of this project were built from public ISA
documentation and observed behaviour. Reference projects were consulted
for facts and semantics only; no code was copied from them. Imported
third-party code and data are confined to `third_party/` and the
credited AGC register defaults table, and are credited below.

No game code, game assets, firmware, keys, shader binaries, or captures
are included in or distributed with this repository. Bring your own
legally dumped games.

## Licenses and credits

my-ps5-emu is licensed under the GNU General Public License v3.0
(see `LICENSE`).

- `third_party/bbcpu`: CPU sources imported from bloodborne-recomp
  (https://github.com/bloodborne-native/bloodborne-recomp, commit
  b9652d75), GPL-2.0-or-later, with original notices retained. That
  project credits bbport by deadinside28 and shadPS4. Local changes are
  listed in `third_party/bbcpu/UPSTREAM.md`.
- `third_party/zydis`: the Zydis disassembler (MIT), included as a git
  submodule.
- `src/hle_os/src/agc_register_defaults_data.hpp`: AGC register default
  tables derived from shadPS4 (GPL-2.0-or-later), with thanks.

Clone with submodules:

    git clone --recursive <repository-url>
