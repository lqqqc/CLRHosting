# CLRHost — 用 C++ 在内存中加载 .NET EXE 到本进程

```
CLRHost.exe 你的程序.exe
```

把一个 .NET Framework 4.8 的 EXE 加载到 **CLRHost.exe 自身进程内** 执行，全程不写磁盘，运行时零噪音。

---

## 目录

- [原理概述](#原理概述)
- [为什么不能直接用 ExecuteInDefaultAppDomain](#为什么不能直接用-executeindefaultappdomain)
- [架构](#架构)
- [文件结构](#文件结构)
- [代码逐层讲解](#代码逐层讲解)
  - [CLRHost.h](#clrhosth)
  - [CLRHost.cpp — 初始化与 CLR Hosting](#clrhostcpp--初始化与-clr-hosting)
  - [CLRHost.cpp — 内存加载 ExecuteFromMemory](#clrhostcpp--内存加载-executefrommemory)
  - [CLRHost.cpp — #import mscorlib.tlb 与智能指针](#clrhostcpp--import-mscorlibtlb-与智能指针)
  - [ManagedLoader 与 ManagedLoaderData.h](#managedloader-与-managedloaderdatagh)
  - [main.cpp](#maincpp)
- [构建方法](#构建方法)
- [如何修改 Loader 行为](#如何修改-loader-行为)
- [常见问题](#常见问题)
- [技术术语表](#技术术语表)

---

## 原理概述

.NET EXE 需要 CLR（Common Language Runtime）才能执行。正常双击时，操作系统通过 mscoree.dll 把 CLR 加载到进程。CLRHost 用 **CLR Hosting API** 主动扮演这个启动者角色：

```
CLRHost.exe                     Loader.dll (6 KB)        目标 EXE
   │                                │                       │
   ├─ CLRCreateInstance             │                       │
   ├─ ICLRRuntimeHost::Start  ──→  CLR 启动                 │
   │                                │                       │
   ├─ TryDirectExecute  ──→  Program.Main(app)              │
   │     失败 (签名不兼容)          │                       │
   │                                │                       │
   └─ ExecuteFromMemory()           │                       │
        ├─ ICorRuntimeHost          │                       │
        │   → GetDefaultDomain      │                       │
        ├─ _AppDomain.Load_3 ──→  从字节数组加载             │
        ├─ _Assembly.GetType_2      │                       │
        ├─ _Type.InvokeMember_3 ──→ Loader.Run(target) ──→  │
        │                                ├─ SetCurrentDirectory
        │                                ├─ Assembly.LoadFrom
        │                                ├─ EntryPoint.Invoke
        │                                └─ return exitCode
        └─ return exitCode                                  │
```

全程只使用了以下 COM 互操作机制：

| 操作 | 说明 |
|------|------|
| `_AppDomain.Load_3(SAFEARRAY(BYTE))` | 从内存字节数组加载 .NET 程序集 |
| `_Assembly.GetType_2(BSTR)` | 按名称查找类型 |
| `_Type.InvokeMember_3(BSTR, BindingFlags, ..., args)` | 反射调用静态方法 |
| `Assembly.LoadFrom(path)` | 从磁盘读取目标 EXE 元数据（只读） |

---

## 为什么不能直接用 ExecuteInDefaultAppDomain

`ICLRRuntimeHost::ExecuteInDefaultAppDomain` 要求方法签名为 `static int MethodName(string)`，但几乎所有 .NET EXE 的 Main 都是 `static int Main(string[])`，`string[]` ≠ `string`，无法直接调用。

所以需要 Loader.dll 作为桥梁——它符合 `ExecuteInDefaultAppDomain` 的签名要求，内部用反射调用目标 EXE 的 EntryPoint。

---

## 文件结构

```
CLRHosting/
├── CLRHost.h                 类声明
├── CLRHost.cpp               核心实现（CLR Hosting + COM 互操作）
├── main.cpp                  命令行入口
├── ManagedLoader/
│   ├── Loader.cs             C# 加载器源码
│   └── ManagedLoader.csproj
├── ManagedLoaderData.h       自动生成：Loader.dll 的字节数组 (6 KB)
├── build.bat                 一键构建脚本
└── README.md                 本文档
```

---

## 代码逐层讲解

### CLRHost.h

```cpp
class CLRHost
{
public:
    HRESULT Initialize();            // 查找并启动 .NET 4.x 运行时
    HRESULT ExecuteMethod(...);      // 调用指定程序集的指定方法
    HRESULT ExecuteAssembly(...);    // 智能执行任意 .NET EXE
    HRESULT Shutdown();              // 停止 CLR 并释放 COM 接口

private:
    ICLRMetaHost*    m_pMetaHost;    // CLR 元宿主
    ICLRRuntimeInfo* m_pRuntimeInfo; // 运行时信息
    ICLRRuntimeHost* m_pClrHost;     // 运行时宿主（核心控制接口）
    bool             m_initialized;

    HRESULT ExecuteFromMemory(...);  // 通过 COM 从内存加载
};
```

三个 COM 接口指针的关系：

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

### CLRHost.cpp — 初始化与 CLR Hosting

#### Initialize() — 启动 CLR

```cpp
CLRCreateInstance(CLSID_CLRMetaHost)         // 获取元宿主
  → GetRuntime(L"v4.0.30319")               // 定位 .NET 4.x
  → IsLoadable()                             // 检查是否可加载
  → GetInterface(CLSID_CLRRuntimeHost)       // 获取运行时宿主
  → Start()                                  // 正式启动 CLR
```

关键细节：
- `v4.0.30319` 是 .NET Framework 4.x 的**固定版本号**，无论安装的是 4.5/4.6/4.7/4.8，都填这个值
- `Start()` 执行后，.NET 运行时就在当前进程中活跃了

#### TryDirectExecute() — 快速路径

```cpp
struct { const wchar_t* type; const wchar_t* method; } candidates[] = {
    { L"Program", L"Main" },
    { L"App",    L"Main" },
    { L"Startup",L"Main" },
    { L"Module", L"Main" },
};
```

遍历 4 个常见的入口签名组合，用 `ExecuteInDefaultAppDomain` 直接调用。
绝大多数 EXE 的 `Main(string[])` 会被拒绝（HRESULT 错误码 0x80131522），触发回退。

---

### CLRHost.cpp — 内存加载 ExecuteFromMemory

```
CoInitializeEx(COINIT_MULTITHREADED)         ← 初始化 COM 套间

ICorRuntimeHost::GetDefaultDomain            ← 获取默认 AppDomain
  → QI(_AppDomain)                          ← 获取 _AppDomain 接口

_AppDomain::Load_3(pSa)                     ← 从 SAFEARRAY(BYTE) 加载 Loader.dll
  → 返回 _Assembly*                         ← 已加载的程序集

_Assembly::GetType_2(L"Loader")              ← 查找 Loader 类型
  → 返回 _Type*

_Type::InvokeMember_3(L"Run", ...)           ← 反射调用
  → Loader.Run("target.exe|args")
  → 返回 exitCode
```

#### CoInitializeEx

COM 需要在调用前初始化当前线程的套间。`COINIT_MULTITHREADED` = 多线程套间，与 CLR 的默认模型兼容。

#### GetDefaultDomain

`ICLRRuntimeHost` 没有提供获取 `_AppDomain` 接口的方法。`ICorRuntimeHost::GetDefaultDomain` 是 .NET 2.0 时代遗留的 API，在 .NET 4.x 中仍然可用，唯一目的就是返回默认 AppDomain 的 COM 接口。

#### SAFEARRAY 的创建

```cpp
SAFEARRAY* pSa = SafeArrayCreateVector(VT_UI1, 0, g_ManagedLoaderDllSize);
void* pRaw;
SafeArrayAccessData(pSa, &pRaw);
memcpy(pRaw, g_ManagedLoaderDll, g_ManagedLoaderDllSize);
SafeArrayUnaccessData(pSa);
```

- `VT_UI1` = 无符号 8 位整数（即 `byte`）
- `SafeArrayCreateVector` 创建一维数组
- `SafeArrayAccessData` 锁定数组并返回内部指针
- 操作完后调用 `SafeArrayUnaccessData` 解锁

#### Load_3 vs Load

`_AppDomain` 有多个 `Load` 重载，COM 接口用后缀编号区分：

| 方法 | 参数 | 说明 |
|------|------|------|
| `Load` | `_AssemblyName*` | 按程序集名加载 |
| `Load_2` | `BSTR` | 按字符串名称加载 |
| **`Load_3`** | `SAFEARRAY*` | **从字节数组加载（本项目使用）** |
| `Load_4` | `SAFEARRAY*`, `SAFEARRAY*` | 带符号文件 |

#### InvokeMember_3 的参数

`_Type::InvokeMember_3` 的完整签名：

```cpp
HRESULT InvokeMember_3(
    BSTR name,                    // 方法名 "Run"
    enum BindingFlags invokeAttr, // InvokeMethod | Static | Public
    _Binder* Binder,              // nullptr
    VARIANT Target,               // VT_NULL（静态方法传 null）
    SAFEARRAY* args,              // ["target.exe|args"]
    VARIANT* pRetVal);            // → exitCode (VT_I4)
```

BindingFlags 枚举值：

| 名称 | 值 | 含义 |
|------|-----|------|
| `BindingFlags_InvokeMethod` | 256 | 调用方法 |
| `BindingFlags_Static` | 8 | 静态成员 |
| `BindingFlags_Public` | 16 | 公有成员 |

参数数组的构造：

```cpp
SAFEARRAY* pArgs = SafeArrayCreateVector(VT_VARIANT, 0, 1);
VARIANT vElem;
V_VT(&vElem) = VT_BSTR;
V_BSTR(&vElem) = SysAllocString(L"target.exe|args");
long idx = 0;
SafeArrayPutElement(pArgs, &idx, &vElem);
VariantClear(&vElem);
```

.NET 的 `object[]` 在 COM 中表示为 `SAFEARRAY(VARIANT)`。每个元素是一个 `VARIANT`，`VT_BSTR` 对应 C# 的 `string`。

---

### CLRHost.cpp — #import mscorlib.tlb 与智能指针

靠近文件顶部的关键声明：

```cpp
#import "mscorlib.tlb" no_namespace named_guids \
    raw_interfaces_only, raw_native_types \
    exclude("IObjectHandle", "Object", "IServiceProvider", ...)
```

`#import "mscorlib.tlb"` 指示 MSVC 解析 .NET Framework 核心类型库，生成临时的 `.tlh`/`.tli` 头文件，其中包含了 `_AppDomain`、`_Assembly`、`_Type` 等 COM 接口的 C++ 定义。

各参数含义：

| 参数 | 说明 |
|------|------|
| `no_namespace` | 不将类型放入命名空间 |
| `named_guids` | 生成 GUID 常量（如 `CLSID_AppDomain`） |
| `raw_interfaces_only` | 只生成纯虚方法表，不生成异常包装 |
| `raw_native_types` | 使用原生 C++ 类型（如 `char*`）而非 COM 智能类型 |
| `exclude(...)` | 排除与 Windows SDK 冲突的类型名 |

由于 `raw_interfaces_only` 禁用了智能指针的自动生成，需要手动声明：

```cpp
_COM_SMARTPTR_TYPEDEF(_AppDomain, __uuidof(_AppDomain));
_COM_SMARTPTR_TYPEDEF(_Assembly, __uuidof(_Assembly));
_COM_SMARTPTR_TYPEDEF(_Type, __uuidof(_Type));
```

这使 `_AppDomainPtr` 等智能指针类型可用，自动管理 `AddRef`/`Release`。

使用模式：

```cpp
_AppDomain* pRaw = nullptr;
hr = pDomainUnk->QueryInterface(__uuidof(_AppDomain), (void**)&pRaw);
_AppDomainPtr pAppDomain;
pAppDomain.Attach(pRaw);        // 接管指针，自动管理生命周期
```

---

### ManagedLoader 与 ManagedLoaderData.h

ManagedLoader 是一个 C# 类库（`<OutputType>Library</OutputType>`），暴露唯一方法：

```csharp
public static int Run(string input)
```

它负责：
1. 解析 `input` 为 `assemblyPath|arguments`
2. 切换到目标 EXE 所在目录（`SetCurrentDirectory`）
3. 注册 `AssemblyResolve` 事件（从目标目录加载依赖 DLL）
4. 用 `Assembly.LoadFrom` 加载目标程序集
5. 获取 `EntryPoint`，根据参数签名构造调用
6. 返回退出码

`ManagedLoaderData.h` 由 `build.bat` 自动生成，包含 `ManagedLoader.dll` 的完整字节：

```cpp
static const BYTE g_ManagedLoaderDll[] = {
    0x4D, 0x5A, 0x90, 0x00, ...   // PE 文件头
};
static const DWORD g_ManagedLoaderDllSize = 6144;
```

字节数组以 `0x4D 0x5A`（"MZ"）开头——这是所有 Windows PE 文件的标准标识。

---

### main.cpp

三种调用模式：

| 命令行 | 说明 |
|--------|------|
| `CLRHost.exe app.exe` | 自动模式（推荐） |
| `CLRHost.exe app.exe "args"` | 带参数 |
| `CLRHost.exe app.exe Type Method [arg]` | 指定类型/方法 |

入口点使用 `wmain` 而非 `main`，使 `argv` 中的字符串为宽字符（`wchar_t*`），支持 Unicode 路径。

---

## 构建方法

### 前置条件

- Visual Studio 2022+（需要"使用 C++ 的桌面开发"工作负载）
- .NET SDK（用于编译 Loader.cs）

### 一键构建

```cmd
build.bat
```

脚本自动完成三步：编译 C# → 生成字节数组头文件 → 编译 C++。

### 手动分步

```cmd
:: 1. 编译 Loader.cs
dotnet build ManagedLoader\ManagedLoader.csproj -c Release -o build\ManagedLoader

:: 2. 生成 ManagedLoaderData.h (PowerShell)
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

:: 3. 编译 CLRHost.exe
cl /EHsc /std:c++17 /Febuild\CLRHost.exe main.cpp CLRHost.cpp ^
    /link mscoree.lib oleaut32.lib ole32.lib
```

---

## 如何修改 Loader 行为

编辑 `ManagedLoader\Loader.cs`，例如添加日志：

```csharp
public static int Run(string input)
{
    Console.Error.WriteLine("[Loader] 加载目标: " + input);
    // ... 原有逻辑 ...
    Console.Error.WriteLine("[Loader] 退出码: " + exitCode);
    return exitCode;
}
```

修改后重新运行 `build.bat`，脚本自动：
1. 重新编译 `Loader.cs`
2. 重新生成 `ManagedLoaderData.h`
3. 重新编译 `CLRHost.exe`

---

## 常见问题

### Q1: Loader.dll 为什么不自带 EntryPoint？

因为 C# 类库（`<OutputType>Library</OutputType>`）没有入口点。代码通过 `_Assembly::GetType_2("Loader")` 按类型名查找，再调用 `_Type::InvokeMember_3`。

### Q2: .NET 5+/6+/Core 能用吗？

不能。本项目使用 .NET Framework 的 CLR Hosting API（`mscoree.dll`）。.NET Core 使用不同的 `hostfxr` 库和 `nethost` API，接口完全不同。

### Q3: Procmon 能看到什么？

筛选 `Process Name is CLRHost.exe`，只能看到：
- 目标 EXE 文件的 `CreateFile` / `ReadFile`（通过 `Assembly.LoadFrom` 读取元数据）
- 目标目录下依赖 DLL 的 `CreateFile` / `ReadFile`

没有 `CLRHost_Loader.dll` 相关的任何文件操作——Loader.dll 的加载在内存中完成，不产生文件系统事件。

### Q4: _AppDomain 和 _AppDomainPtr 的关系？

`_AppDomain` 是纯虚接口类（继承自 `IUnknown`），`_AppDomainPtr` 是 `_com_ptr_t<_AppDomain>` 的别名，自动管理引用计数。通过 `.Attach()` 接管原始指针的所有权。

### Q5: 为什么用 `raw_interfaces_only`？

避免生成异常包装代码。直接在 vtable 层调用方法，返回 `HRESULT`，由我们显式检查错误。省去了 `_com_error` 异常处理的不可控性。

### Q6: 方法名后的 `_2`、`_3` 后缀是什么？

COM 接口不支持方法重载（不能有同名不同参的方法）。.NET Framework 的类型库导出工具给每个重载分配一个编号：`Load`、`Load_2`、`Load_3`...对应 .NET 中同名不同参的多个版本。

---

## 技术术语表

| 术语 | 说明 |
|------|------|
| CLR | Common Language Runtime，.NET 虚拟机 |
| CLR Hosting | 用原生代码加载和控制 CLR 的技术 |
| COM | Component Object Model，Windows 组件对象模型 |
| AppDomain | 应用程序域，.NET 中的隔离执行环境 |
| CCW | COM Callable Wrapper，COM 可调用包装 |
| SAFEARRAY | COM 安全数组，可跨语言传递 |
| VARIANT | COM 变体类型，可容纳任意值 |
| BSTR | COM 字符串类型（带长度前缀的宽字符串） |
| mscoree.dll | .NET 运行时入口 DLL |
| Fusion | .NET 程序集加载器（负责定位和加载 DLL） |
| BindingFlags | .NET 反射中用于筛选成员的枚举 |
