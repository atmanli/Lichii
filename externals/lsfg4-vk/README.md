# LSFG4-VK by AreChen

Source: [AreChen/LSFG4-VK at 3f3a5ea25c7eda994b8d4f4e6db0a000056dbd65](https://github.com/AreChen/LSFG4-VK/tree/3f3a5ea25c7eda994b8d4f4e6db0a000056dbd65).
The [source archive](https://github.com/AreChen/LSFG4-VK/archive/3f3a5ea25c7eda994b8d4f4e6db0a000056dbd65.tar.gz)
has SHA-512 `0ba431752736266fc07d31a8d25c7a8c71f6c68f7361258ad3487c2b6955825e8a5a01b6a30b204c6045813626a5fab68093afaff23b7d600c1b0cccfd1d502e`.

Lichii builds the desktop runtime and its synthetic plan test. The local CMake
file uses Lichii's Vulkan headers. The device, capability checks, executor and
test use Lichii's existing Vulkan dispatch table instead of linking a second
loader. The wrapper selects the Vulkan platform before DXVK includes Vulkan.
`vk4.hpp` undefines Xlib's `Bool` macro so it does not hide DXVK's enum value.
Lichii moved one `scount` declaration in `dxbc_compiler.cpp` to avoid shadowing
a local variable. No model, shader dump or Lossless Scaling program is included.
Review the source, dependencies and notices again before changing the revision.

See [GPLv3](LICENSE), [provenance and third-party licences](NOTICE.md) and the
[Khronos SPIR-V permission notice](third_party/dxbc/Khronos.txt).
