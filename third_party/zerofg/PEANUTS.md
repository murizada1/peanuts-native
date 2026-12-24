# ZeroFG (frame generation without Lossless.dll)

- Upstream: <https://github.com/ZeroFGLabs/ZeroFG> (it moved there from `hy300leosquizz-ctrl/ZeroFG`), release 1.3.0, tag `v1.3.0` = commit
  `1e4b887c535d68d94051a9603026d04f60994e0b` (2026-12-11). Pin the tag: upstream `main` already removed `Mode::kZero` after it, so the next
  version is an API change.
- License: `Apache-2.0 OR GPL-2.0-or-later`, at the user's option. **Peanuts uses it under Apache-2.0** ([LICENSE](LICENSE)). The GPL-2.0 text is
  kept as shipped ([LICENSE-GPL-2.0](LICENSE-GPL-2.0)), as ZeroFG's [ATTRIBUTION.md](ATTRIBUTION.md) asks. ZeroFG has no `NOTICE` file.
- Local changes: none. Every file is byte for byte the commit's: [ZEROFG.sha256](ZEROFG.sha256) names the commit and every file's SHA-256, and
  `tests/test_zerofg_vendor.py` fails when a file here is changed, added or taken away.
- Kept: `include/`, `src/`, `shaders/` (the GLSL sources and the compiled SPIR-V in `shaders/prebuilt/rc3/`, so the preferred form for
  modification travels with the compiled one), `CMakeLists.txt`, `tools/compile_vulkan13_shader.py` (the shader compiler `CMakeLists.txt`
  names), `LICENSE`, `LICENSE-GPL-2.0`, `ATTRIBUTION.md`, `INTEGRATION.md`, `README.md`.
- Left out: `host/` (the presenter and the host kits; `host/xendroid/` and `host/portable/include/xenia/` also carry Xenia's BSD-3-Clause code),
  `legacy/` (RC4 and BacterIA, MIT), `docs/`, `tools/droiddeck_regimes.ps1`, `tools/inline_pacer_check.cc`. Peanuts keeps its own pacer and
  present and uses only the engine (`zerofg::Interpolator`).
- Shaders: a Peanuts build uses the shipped SPIR-V only (`ZEROFG_PREBUILT_SHADERS=ON`), so no glslang or spirv-opt runs at build time and the
  APK does not depend on the builder's tool versions.

Updating: download the new tag, copy the same files over this folder, write `ZEROFG.sha256` again (first line `# zerofg <commit> <tag>`, then
`<sha256>  <path>` for every file but this one and the list), and change the version and commit here, in [../README.md](../README.md) and in
`app/NOTICE.md`.
