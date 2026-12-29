# LSFG4-VK by AreChen

Source: [AreChen/LSFG4-VK at f77fa3d24ac9efbea5b921414f78064809937004](https://github.com/AreChen/LSFG4-VK/tree/f77fa3d24ac9efbea5b921414f78064809937004).
The [source archive](https://github.com/AreChen/LSFG4-VK/archive/f77fa3d24ac9efbea5b921414f78064809937004.tar.gz)
has SHA-512 `ac887a2aa48e7978dbd3731e2cec55838603b514c87e315c2b4c961e202eda97aa19a41a4320693e9646273d49d8a65b7904afd17b20de4f77dcd08093801403`.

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
