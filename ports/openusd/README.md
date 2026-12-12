# OpenUSD

OpenUSD core for QNX 8.0 (aarch64le, x86_64): Pixar's [OpenUSD](https://github.com/PixarAnimationStudios/OpenUSD)
`v26.11.1` (latest release, 2026-10-21) without Python, imaging or usdview. That is the libraries that read,
compose and write USD (`tf`, `vt`, `gf`, `sdf`, `pcp`, `usd`, `usdGeom`, `usdShade`, `usdLux`, `usdSkel`,
`usdUtils`, the validators, ...) and the C++ tools (`usdcat`, `usdtree`, `usdchecker`, `usdzip`, `sdfdump`,
`sdffilter`). The gateway's `usdd` uses it to keep the plant as a live stage ([docs/usd.md](../../docs/usd.md)).

**NOTE**: like the qnx-ports recipes, this builds on a Linux host.

```bash
. ~/qnx800/qnxsdp-env.sh
make -C build-files/ports/oneTBB install          # oneTBB from qnx-ports, into the SDP
git clone --depth 1 --branch v26.11.1 https://github.com/PixarAnimationStudios/OpenUSD.git
ports/openusd/build.sh OpenUSD aarch64            # or x86_64; applies the patch, installs into ./openusd-install-<arch>
RPATH=/data/usdd/lib ports/openusd/build.sh OpenUSD aarch64   # for the gateway's usdd: libraries find each other there
```

## The patch

`openusd-26.11.1-qnx.patch`, 20 files. Besides Linux, macOS and Windows, OpenUSD supports WebAssembly, and most
of the port follows that pattern: a new `ARCH_OS_QNX` in `pxr/base/arch`, with QNX's own calls where Linux uses
something QNX does not have.

| Where | QNX | Linux does |
| --- | --- | --- |
| `arch/defines.h` | `ARCH_OS_QNX` from `__QNX__` | |
| `arch/fileSystem.*` | `statvfs`; a `FILE*`'s path from `iofdinfo()`; `st_mtim`/`st_atim`/`st_ctim`; temporary files in `/tmp` | `statfs`; `/proc/self/fd`; `/var/tmp` |
| `arch/systemInfo.cpp` | executable path from `/proc/self/exefile` (text) | `/proc/self/exe` (symlink) |
| `arch/threads.cpp` | thread names with `pthread_setname_np`/`getname_np` (99 bytes); no thread priority, as documented for platforms without it | names (15 bytes), `nice` |
| `arch/stackTrace.cpp` | frames from gcc's unwinder (`_Unwind_Backtrace`, declared only with `_GNU_SOURCE` on QNX) | same unwinder |
| `arch/align.cpp` | `posix_memalign`: C11 `aligned_alloc` may refuse a size that is not a multiple of the alignment | `aligned_alloc` |
| `arch/assumptions.cpp`, `daemon.cpp`, `debugger.cpp`, `math.h`, `symbols.cpp` | cache line 64 bytes; `sysconf(_SC_OPEN_MAX)`; `sincos`; `dladdr` without `_GNU_SOURCE`; headers | |
| `arch/CMakeLists.txt` | link `libregex` (POSIX regex is not in libc on QNX) | |
| `tf/fileUtils.cpp` | **`struct dirent` ends in a flexible `d_name[]` on QNX**: `readdir_r()` into one on the stack wrote every file name past its end. The entry now has room for `NAME_MAX` | `d_name[256]` |
| `tf/atomicRenameUtil.cpp`, `tf/diagnostic.cpp` | BSD mode macros `DEFFILEMODE`, `ACCESSPERMS`; `<unistd.h>` for `_exit` | from glibc headers |
| `gf/numericCast.h` | `std::isnan`/`isinf` on `GfHalf` through `double` (libc++ takes only arithmetic types; every half is exact in a double) | libstdc++ converts |
| tests | `testThreads.cpp`: QNX names threads but has no priority; BSD mode macros in two `tf` tests | |

The build links executables with `-Wl,-E`: QNX's libc++ compares `type_info` by address, so a type defined in
both a program and a plugin it loads has to resolve to one copy, and stack traces need the names.

**Do not ship `libtbbmalloc`** next to USD: with it present every USD program hangs before `main()`. TBB's
allocator setup `dlopen()`s it inside a `std::call_once`, and on QNX a `dlopen()` during start-up runs other
libraries' constructors, which re-enter the same `call_once` on the same thread (reproducer and report:
[qnx-ports/build-files#344](https://github.com/qnx-ports/build-files/issues/344)). Without it TBB uses `malloc`.

## Tests on the target

USD registers its tests with CTest and runs them through its own `cmake/macros/testWrapper.py`, which needs
Python on the machine that runs the test. QNX 8.0 has Python 3, so the tests run on the target:
`gen_tests.py` turns the build tree's CTest files into a list with the install paths moved, and `run_tests.py`
runs that list with USD's wrapper (`LD_LIBRARY_PATH` = the install's `lib`).

`build.sh` builds a clean `v26.11.1` checkout for both aarch64le and x86_64 without errors; the tests ran on
aarch64le only (no x86_64 QNX target here).

On a Raspberry Pi 4 (QNX 8.0, aarch64le), 15 Nov 2026: **270 of 275 pass.** The five others:

- `TfFileUtils`, `TfPathUtils`: the tests expect `/etc` to be a real directory and `realpath("/./etc/./../etc/passwd")`
  to be `/etc/passwd`. On this QNX image `/etc` is a symlink to `/system/etc` (macOS has the same, and USD's tests
  use `/private/etc` there).
- `testUsdUtilsTimeCodeRangeCpp`: QNX's `strtod` is not correctly rounded for some inputs ("0.7" and "456.7"
  come back one unit in the last place away from the literal), so a frame spec written and read back is not
  equal. USD's own `.usda` parser uses its correctly rounded double-conversion, so layers are not affected.
- `testSdfUsdcMalformed_ASSET`, `_PREAD`: not solved. With the two non-default `.usdc` readers (`USDC_USE_ASSET`,
  `USDC_USE_PREAD`) and several threads, reading the test's deliberately malformed arrays crashes in 7 to 8 of 10
  runs (in `VtArray::resize`, from `Sdf_CrateFile::_UnpackValue`); never with one thread
  (`PXR_WORK_THREAD_LIMIT=1`) and never with the default reader (memory-mapped). Ruled out so far: QNX's
  allocator on huge sizes (returns NULL, `new` throws), the array size overflow guard, thread stack size.
