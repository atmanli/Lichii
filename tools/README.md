# Tools

Tools for Eden and other subprojects. When adding new scripts please use `#!/bin/sh -e` or `#!/usr/bin/env <interpreter>` (for `.py`, `.rb`, or `.perl`). Keep scripts POSIX compliant (i.e not require hard `bash` to run, just plain old `sh`).

## Third-Party

- [CPMUtil Scripts](./cpm)

## Binaries

- `maxwell-spirv`: Converts Maxwell shaders (dumped from `.ash` files) into SPIR-V code (emitted into STDOUT).
- `maxwell-disas`: Dumb raw Maxwell disassembler.
- `maxwell-ir`: Dump generated IR of Maxwell shaders.

`maxwell-ir` and `maxwell-spirv` take `<program file> [--stage <name>]` (`maxwell-spirv <program file> -n` runs its reference recompiler instead). They translate a dump as the stage its name gives (`<program>_<hash>_fs.ash`: `vs`, `tc`, `te`, `gs`, `fs`, `cs` or `va`), or as `--stage` says; task and mesh dumps (suffix `uk`) can't be translated. `va` is for `maxwell-ir`: a vertex A program has no SPIR-V entry point of its own (the emulator merges it with its vertex B program), so `maxwell-spirv` refuses it and says so; `--stage vs` translates it as a vertex program instead, which is an approximation.

They read the program words only. The program header is all zero, which is not a neutral program: a fragment program has no colour outputs (so it keeps little more than its side effects), a geometry program has output topology 0, a tessellation control program 0 invocations, and a compute program a local size of 0. Constant buffer reads give 0, shared and local memory sizes are 0, and there is no texture state: a program that asks for a texture's type or pixel format is refused. They exit with an error, and print the message, when the recompiler throws: for a program it refuses, or for a logic, runtime or argument error.

## Scripts

- `generate_converters.py`: Generates converters for given formats of textures (C++ helper).
- `svc_generator.py`: Generates the files `src/core/hle/kernel/svc.cpp` and `src/core/hle/kernel/svc.h` based off prototypes.
- `shellcheck.sh`: Ensure POSIX compliance (and syntax sanity) for all tools in this directory and subdirectories.
- `llvmpipe-run.sh`: Sets environment variables needed to run any command (or Eden) with llvmpipe.
- `optimize-assets.sh`: Optimizes PNG assets with OptiPng.
- `update-cpm.sh`: Updates CPM.cmake to the latest version.
- `moltenvk/build-dylib.sh`: Builds the MoltenVK dylib that `cpmfile.json` pins, with a chosen SPIRV-Cross revision (see `tools/moltenvk/README.md`)
    * Requires: macOS with full Xcode, cmake, ninja, git
- `update-icons.sh`: Rebuild all icons (macOS, Windows, bitmaps) based on the master SVG file (`dist/dev.eden_emu.eden.svg`)
    * Also optimizes the master SVG
    * Requires: `png2icns` (libicns), ImageMagick, [`svgo`](https://github.com/svg/svgo)
- `dtrace-tool.sh`
- `lanczos-gen.pl`: Generates constants for the Lanczos filter.
- `clang-format.sh`: Runs `clang-format` on the entire codebase.
    * Requires: clang
- `find-unused-strings.sh`: Find any unused strings in the Android app (XML -> Kotlin).
- `cpp-lint.sh`: Homemade dumb C++ linter.
- `fuzzsettings.cpp`: Fuzz settings files.

## Android

It's recommended to run these scripts after almost any Android change, as they are relatively fast and important both for APK bloat and CI.

- `unused-strings.sh`: Finds unused strings in `strings.xml` files.
- `stale-translations.sh`: Finds translated strings that aren't present in the source `strings.xml` file.

## Translations

- [Translation Scripts](./translations)
