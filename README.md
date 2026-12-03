## Octopus

Octopus is a low-level systems programming language built to be easy to pick up and work with, compiling directly to native executables (`.exe` / `ELF`).

The language and compiler are designed around the attributes of an actual octopus:

**Fast** | Native execution and a lightweight, arena-backed compiler.\
**Smart** | Helpful diagnostics, static analysis, and deep compile-time reasoning.\
**Defensive** | Safe defaults for low-level systems code without hiding the machine.\
**Capable** | Multipurpose with systems programming at the forefront.

### Contributing
---
Contributions are welcomed and encouraged.

### Building & Testing
---
> [!NOTE]
> Requires a C11 compiler (GCC, Clang, or MSVC) and CMake 3.20+ (Ninja optional, used automatically when available).
>
> Building programs with oc also requires gcc or clang on PATH, which oc invokes to link executables (oc -c needs neither)

#### CMake
---
```sh
# Configure and build (Debug)
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug

# Run unit tests
ctest --test-dir build/debug --output-on-failure

# Strict build treating all warnings as errors
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -DOC_WARNINGS_AS_ERRORS=ON
cmake --build build/debug

# Sanitizer build (ASan + UBSan; trapping UBSan on MinGW)
cmake -S . -B build/sanitize -DCMAKE_BUILD_TYPE=Debug -DOC_SANITIZE=ON
cmake --build build/sanitize
```

#### PowerShell (Windows)

```powershell
# Configure, build (Debug), and run unit tests
.\build.ps1 -Test

# Strict build treating all warnings as errors
.\build.ps1 -Test -Werror

# Release build
.\build.ps1 -Config Release -Test
```

#### Compiler
---
```sh
# Linux
./build/debug/oc --version
./build/debug/oc examples/hello.oct

# Windows
.\build\debug\oc.exe --version
.\build\debug\oc.exe examples\hello.oct
```