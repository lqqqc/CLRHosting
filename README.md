# CLRHost — Load a .NET EXE In-Process from Memory with C++

```
CLRHost.exe your-program.exe
```

Loads a .NET Framework 4.8 EXE into **CLRHost.exe's own process** and executes it — zero disk writes, zero runtime noise.

---

## Table of Contents

- [How It Works](#how-it-works)
- [Why Not Just ExecuteInDefaultAppDomain](#why-not-just-executeindefaultappdomain)
- [Architecture](#architecture)
- [File Structure](#file-structure)
- [Code Walkthrough](#code-walkthrough)
  - [CLRHost.h](#clrhosth)
  - [CLRHost.cpp — Initialization & CLR Hosting](#clrhostcpp--initialization--clr-hosting)
  - [CLRHost.cpp — In-Memory Loading: ExecuteFromMemory](#clrhostcpp--in-memory-loading-executefrommemory)
  - [CLRHost.cpp — #import mscorlib.tlb & Smart Pointers](#clrhostcpp--import-mscorlibtlb--smart-pointers)
  - [ManagedLoader & ManagedLoaderData.h](#managedloader--managedloaderdatagh)
  - [main.cpp](#maincpp)
- [Building](#building)
- [Modifying the Loader Behavior](#modifying-the-loader-behavior)
- [FAQ](#faq)
- [Glossary](#glossary)

---

## How It Works

A .NET EXE needs the CLR (Common Language Runtime) to run. When you double-click it, the OS loads the CLR via `mscoree.dll`. CLRHost uses the **CLR Hosting API** to take over that role:

```
CLRHost.exe                     Loader.dll (6 KB)        Target EXE
   │                                │                       │
   ├─ CLRCreateInstance             │                       │
   ├─ ICLRRuntimeHost::Start  ──→  CLR starts              │
   │                                │                       │
   ├─ TryDirectExecute  ──→  Program.Main(app)             │
   │     FAILS (signature mismatch) │                       │
   │                                │                       │
   └─ ExecuteFromMemory()           │                       │
        ├─ ICorRuntimeHost          │                       │
        │   → GetDefaultDomain      │                       │
        ├─ _AppDomain.Load_3 ──→  Loaded from byte[]       │
        ├─ _Assembly.GetType_2      │                       │
        ├─ _Type.InvokeMember_3 ──→ Loader.Run(target) ──→ │
        │                                ├─ SetCurrentDirectory
        │                                ├─ Assembly.LoadFrom
        │                                ├─ EntryPoint.Invoke
        │                                └─ return exitCode
        └─ return exitCode                                  │
```

The entire process uses these COM interop mechanisms:

| Operation | Description |
|-----------|-------------|
| `_AppDomain.Load_3(SAFEARRAY(BYTE))` | Load a .NET assembly from a memory byte array |
| `_Assembly.GetType_2(BSTR)` | Find a type by name |
| `_Type.InvokeMember_3(BSTR, BindingFlags, ..., args)` | Reflection-invoke a static method |
| `Assembly.LoadFrom(path)` | Read target EXE metadata from disk (read-only) |

---

## Why Not Just ExecuteInDefaultAppDomain

`ICLRRuntimeHost::ExecuteInDefaultAppDomain` requires the signature `static int MethodName(string)`, but virtually every .NET EXE has `static int Main(string[])`. `string[] ≠ string`, so the direct call fails.

The Loader.dll bridges this gap — it matches the signature `ExecuteInDefaultAppDomain` expects, then internally uses reflection to call the target EXE's `EntryPoint`.

---

## File Structure

```
CLRHosting/
├── CLRHost.h                 Class declaration
├── CLRHost.cpp               Core implementation (CLR Hosting + COM interop)
├── main.cpp                  Entry point
├── ManagedLoader/
│   ├── Loader.cs             C# loader source
│   └── ManagedLoader.csproj
├── ManagedLoaderData.h       Auto-generated: byte array of Loader.dll (6 KB)
├── build.bat                 One-click build script
├── README.md                 Documentation (English)
└── README-zh.md              Documentation (Chinese)
```

---

## Code Walkthrough

### CLRHost.h

```cpp
class CLRHost
{
public:
    HRESULT Initialize();            // Find & start .NET 4.x runtime
    HRESULT ExecuteAssembly(...);    // Execute any .NET EXE
    HRESULT Shutdown();              // Stop CLR & release COM interfaces

private:
    ICLRMetaHost*    m_pMetaHost;    // CLR meta-host (runtime version discovery)
    ICLRRuntimeInfo* m_pRuntimeInfo; // Runtime info
    ICLRRuntimeHost* m_pClrHost;     // Runtime host (core control interface)
    bool             m_initialized;

    HRESULT ExecuteFromMemory(...);  // Load & execute from memory via COM
};
```

Relationship between the three COM interface pointers:

```
ICLRMetaHost ──GetRuntime──→ ICLRRuntimeInfo
                                   │
                                   ├── GetInterface(CLSID_CorRuntimeHost)
                                   │     → ICorRuntimeHost
                                   │         → GetDefaultDomain → _AppDomain
                                   │
                                   └── GetInterface(CLSID_CLRRuntimeHost)
                                         → ICLRRuntimeHost
                                             → Start() / ExecuteInDefaultAppDomain()
```

---

### CLRHost.cpp — Initialization & CLR Hosting

#### Initialize() — Start the CLR

```cpp
CLRCreateInstance(CLSID_CLRMetaHost)         // Get meta-host
  → GetRuntime(L"v4.0.30319")               // Locate .NET 4.x
  → IsLoadable()                             // Check if loadable
  → GetInterface(CLSID_CLRRuntimeHost)       // Get runtime host
  → Start()                                  // Start the CLR
```

Key details:
- `v4.0.30319` is the **fixed version string** for .NET Framework 4.x — whether you have 4.5, 4.6, 4.7, or 4.8, this string is always the same.
- After `Start()`, the .NET runtime is active in the current process.

#### TryDirectExecute() — Fast Path

```cpp
struct { const wchar_t* type; const wchar_t* method; } candidates[] = {
    { L"Program", L"Main" },
    { L"App",    L"Main" },
    { L"Startup",L"Main" },
    { L"Module", L"Main" },
};
```

Tries 4 common entry-point signatures via `ExecuteInDefaultAppDomain`. Most EXEs with `Main(string[])` will be rejected (HRESULT 0x80131522), triggering the fallback.

---

### CLRHost.cpp — In-Memory Loading: ExecuteFromMemory

```
CoInitializeEx(COINIT_MULTITHREADED)         ← Initialize COM apartment

ICorRuntimeHost::GetDefaultDomain            ← Get default AppDomain
  → QI(_AppDomain)                          ← Get _AppDomain interface

_AppDomain::Load_3(pSa)                     ← Load Loader.dll from SAFEARRAY(BYTE)
  → Returns _Assembly*                      ← The loaded assembly

_Assembly::GetType_2(L"Loader")              ← Find Loader type
  → Returns _Type*

_Type::InvokeMember_3(L"Run", ...)           ← Reflection invoke
  → Loader.Run("target.exe|args")
  → Returns exitCode
```

#### CoInitializeEx

COM must be initialized on the calling thread. `COINIT_MULTITHREADED` = multi-threaded apartment, compatible with CLR's default model.

#### GetDefaultDomain

`ICLRRuntimeHost` provides no way to obtain the `_AppDomain` interface. `ICorRuntimeHost::GetDefaultDomain` is a legacy API from .NET 2.0 that remains available in .NET 4.x — its sole purpose is returning the default AppDomain's COM interface.

#### Creating a SAFEARRAY

```cpp
SAFEARRAY* pSa = SafeArrayCreateVector(VT_UI1, 0, g_ManagedLoaderDllSize);
void* pRaw;
SafeArrayAccessData(pSa, &pRaw);
memcpy(pRaw, g_ManagedLoaderDll, g_ManagedLoaderDllSize);
SafeArrayUnaccessData(pSa);
```

- `VT_UI1` = unsigned 8-bit integer (i.e., `byte`)
- `SafeArrayCreateVector` creates a one-dimensional array
- `SafeArrayAccessData` locks the array and returns the internal pointer
- `SafeArrayUnaccessData` unlocks the array when done

#### Load_3 vs Load

`_AppDomain` has multiple `Load` overloads, distinguished by numeric suffixes in the COM interface:

| Method | Parameters | Description |
|--------|------------|-------------|
| `Load` | `_AssemblyName*` | Load by assembly name |
| `Load_2` | `BSTR` | Load by display name string |
| **`Load_3`** | `SAFEARRAY*` | **Load from byte array (project default)** |
| `Load_4` | `SAFEARRAY*`, `SAFEARRAY*` | Load with symbol file |

#### InvokeMember_3 Parameters

Full signature of `_Type::InvokeMember_3`:

```cpp
HRESULT InvokeMember_3(
    BSTR name,                    // Method name "Run"
    enum BindingFlags invokeAttr, // InvokeMethod | Static | Public
    _Binder* Binder,              // nullptr
    VARIANT Target,               // VT_NULL (static method = null)
    SAFEARRAY* args,              // ["target.exe|args"]
    VARIANT* pRetVal);            // → exitCode (VT_I4)
```

BindingFlags values:

| Name | Value | Meaning |
|------|-------|---------|
| `BindingFlags_InvokeMethod` | 256 | Invoke a method |
| `BindingFlags_Static` | 8 | Static member |
| `BindingFlags_Public` | 16 | Public member |

Building the parameter array:

```cpp
SAFEARRAY* pArgs = SafeArrayCreateVector(VT_VARIANT, 0, 1);
VARIANT vElem;
V_VT(&vElem) = VT_BSTR;
V_BSTR(&vElem) = SysAllocString(L"target.exe|args");
long idx = 0;
SafeArrayPutElement(pArgs, &idx, &vElem);
VariantClear(&vElem);
```

.NET's `object[]` is represented as `SAFEARRAY(VARIANT)` in COM. Each element is a `VARIANT`, with `VT_BSTR` corresponding to C#'s `string`.

---

### CLRHost.cpp — #import mscorlib.tlb & Smart Pointers

The key directive near the top of the file:

```cpp
#import "mscorlib.tlb" no_namespace named_guids \
    raw_interfaces_only, raw_native_types \
    exclude("IObjectHandle", "Object", "IServiceProvider", ...)
```

`#import "mscorlib.tlb"` instructs MSVC to parse the .NET Framework core type library, generating temporary `.tlh`/`.tli` headers that contain C++ definitions of COM interfaces like `_AppDomain`, `_Assembly`, and `_Type`.

Parameter meanings:

| Parameter | Description |
|-----------|-------------|
| `no_namespace` | Don't wrap types in a namespace |
| `named_guids` | Generate GUID constants (e.g. `CLSID_AppDomain`) |
| `raw_interfaces_only` | Generate pure virtual method tables only, no exception wrappers |
| `raw_native_types` | Use native C++ types (e.g. `char*`) instead of COM smart types |
| `exclude(...)` | Exclude types that conflict with Windows SDK |

Since `raw_interfaces_only` disables automatic smart pointer generation, they must be declared manually:

```cpp
_COM_SMARTPTR_TYPEDEF(_AppDomain, __uuidof(_AppDomain));
_COM_SMARTPTR_TYPEDEF(_Assembly, __uuidof(_Assembly));
_COM_SMARTPTR_TYPEDEF(_Type, __uuidof(_Type));
```

This makes `_AppDomainPtr` and similar smart pointer types available, automatically managing `AddRef`/`Release`.

Usage pattern:

```cpp
_AppDomain* pRaw = nullptr;
hr = pDomainUnk->QueryInterface(__uuidof(_AppDomain), (void**)&pRaw);
_AppDomainPtr pAppDomain;
pAppDomain.Attach(pRaw);        // Take ownership, auto-manage lifetime
```

---

### ManagedLoader & ManagedLoaderData.h

ManagedLoader is a C# class library (`<OutputType>Library</OutputType>`) exposing a single method:

```csharp
public static int Run(string input)
```

It handles:
1. Parse `input` into `assemblyPath|arguments`
2. Switch to the target EXE's directory (`SetCurrentDirectory`)
3. Register an `AssemblyResolve` event (load dependencies from the target directory)
4. Load the target assembly via `Assembly.LoadFrom`
5. Get `EntryPoint` and invoke it according to its parameter signature
6. Return the exit code

`ManagedLoaderData.h` is auto-generated by `build.bat` and contains the raw bytes of `ManagedLoader.dll`:

```cpp
static const BYTE g_ManagedLoaderDll[] = {
    0x4D, 0x5A, 0x90, 0x00, ...   // PE header
};
static const DWORD g_ManagedLoaderDllSize = 6144;
```

The byte array begins with `0x4D 0x5A` ("MZ") — the standard identifier for all Windows PE files.

---

### main.cpp

```cpp
int wmain(int argc, wchar_t* argv[])
{
    if (argc != 2)
    {
        std::wcout << L"Usage: CLRHost.exe <assembly_path>" << std::endl;
        return 1;
    }

    CLRHost host;
    HRESULT hr = host.Initialize();
    if (FAILED(hr)) return 2;

    hr = host.ExecuteAssembly(argv[1]);
    if (FAILED(hr)) return 3;

    return 0;
}
```

The entry point uses `wmain` instead of `main`, so `argv` strings are wide characters (`wchar_t*`), supporting Unicode paths.

---

## Building

### Prerequisites

- Visual Studio 2022+ (requires the "Desktop development with C++" workload)
- .NET SDK (for compiling Loader.cs)

### One-Click Build

```cmd
build.bat
```

The script automates three steps: compile C# → generate byte-array header → compile C++.

### Manual Step-by-Step

```cmd
:: 1. Compile Loader.cs
dotnet build ManagedLoader\ManagedLoader.csproj -c Release -o build\ManagedLoader

:: 2. Generate ManagedLoaderData.h (PowerShell)
$bytes = [System.IO.File]::ReadAllBytes("build\ManagedLoader\ManagedLoader.dll")
$lines = @(
    "#pragma once",
    "#include <Windows.h>",
    "",
    "static const BYTE g_ManagedLoaderDll[] = {"
)
for ($i = 0; $i -lt $bytes.Length; $i += 12) {
    $chunk = $bytes[$i..[Math]::Min($i + 11, $bytes.Length - 1)]
    $hex = ($chunk | ForEach-Object { "0x{0:X2}" -f $_ }) -join ","
    $lines += "  " + $hex + ","
}
$lines += "};"
$lines += "static const DWORD g_ManagedLoaderDllSize = $($bytes.Length);"
[System.IO.File]::WriteAllLines("ManagedLoaderData.h", $lines)

:: 3. Compile CLRHost.exe
cl /EHsc /std:c++17 /Febuild\CLRHost.exe main.cpp CLRHost.cpp ^
    /link mscoree.lib oleaut32.lib ole32.lib
```

---

## Modifying the Loader Behavior

Edit `ManagedLoader\Loader.cs`, for example to add logging:

```csharp
public static int Run(string input)
{
    Console.Error.WriteLine("[Loader] Loading target: " + input);
    // ... original logic ...
    Console.Error.WriteLine("[Loader] Exit code: " + exitCode);
    return exitCode;
}
```

Re-run `build.bat` — it automatically:
1. Recompiles `Loader.cs`
2. Regenerates `ManagedLoaderData.h`
3. Recompiles `CLRHost.exe`

---

## FAQ

### Q1: Why doesn't Loader.dll have an EntryPoint?

Because it's a C# class library (`<OutputType>Library</OutputType>`). The code locates the `Loader` type via `_Assembly::GetType_2("Loader")` and calls it via `_Type::InvokeMember_3`.

### Q2: Does this work with .NET 5+/6+/Core?

No. This project uses the .NET Framework CLR Hosting API (`mscoree.dll`). .NET Core uses a different hosting API via the `hostfxr` library and `nethost` — the interfaces are completely different.

### Q3: What does Procmon show?

Filtering by `Process Name is CLRHost.exe`, you'll only see:
- `CreateFile` / `ReadFile` on the target EXE (reading metadata via `Assembly.LoadFrom`)
- `CreateFile` / `ReadFile` on dependency DLLs in the target directory

There are **no** file operations for `CLRHost_Loader.dll` — the Loader is loaded entirely in memory, generating zero filesystem events.

### Q4: What's the difference between _AppDomain and _AppDomainPtr?

`_AppDomain` is a pure virtual interface class (inheriting `IUnknown`). `_AppDomainPtr` is an alias for `_com_ptr_t<_AppDomain>`, which automatically manages reference counting via `.Attach()` to take ownership of a raw pointer.

### Q5: Why use `raw_interfaces_only`?

To avoid generated exception-wrapper code. Methods are called directly at the vtable level and return `HRESULT`, which we check explicitly. This avoids the unpredictability of `_com_error` exception handling.

### Q6: What do the `_2`, `_3` suffixes mean?

COM interfaces don't support method overloading (same name, different parameters). The .NET Framework type library exporter assigns each overload a numeric suffix: `Load`, `Load_2`, `Load_3`... corresponding to multiple overloads of the same .NET method.

---

## Glossary

| Term | Description |
|------|-------------|
| CLR | Common Language Runtime, the .NET virtual machine |
| CLR Hosting | The technology of loading and controlling the CLR from native code |
| COM | Component Object Model, Windows' component object model |
| AppDomain | Application domain, .NET's isolated execution environment |
| CCW | COM Callable Wrapper |
| SAFEARRAY | COM safe array, safely passable across languages |
| VARIANT | COM variant type, can hold any value |
| BSTR | COM string type (wide-character string with length prefix) |
| mscoree.dll | .NET runtime entry point DLL |
| Fusion | .NET assembly loader (locates and loads DLLs) |
| BindingFlags | .NET reflection enum for filtering members |
