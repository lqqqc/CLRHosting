#include "CLRHost.h"
#include "ManagedLoaderData.h"
#include <iostream>

#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "ole32.lib")

// Import mscorlib COM type library for _AppDomain, _Assembly, _Type, etc.
#import "mscorlib.tlb" no_namespace named_guids \
    raw_interfaces_only, raw_native_types \
    exclude("IObjectHandle", "Object", "IServiceProvider", \
            "Type", "Attribute", "GuidAttribute", "ParameterModifier", \
            "IReflect", "CustomAttributeData") \
    rename("System", "MscorlibSystem")

_COM_SMARTPTR_TYPEDEF(_AppDomain, __uuidof(_AppDomain));
_COM_SMARTPTR_TYPEDEF(_Assembly, __uuidof(_Assembly));
_COM_SMARTPTR_TYPEDEF(_Type, __uuidof(_Type));

CLRHost::CLRHost()
    : m_pMetaHost(nullptr)
    , m_pRuntimeInfo(nullptr)
    , m_pClrHost(nullptr)
    , m_initialized(false)
{
}

CLRHost::~CLRHost()
{
    Shutdown();
}

HRESULT CLRHost::Initialize()
{
    if (m_initialized)
        return S_OK;

    HRESULT hr = CLRCreateInstance(CLSID_CLRMetaHost, IID_ICLRMetaHost, (LPVOID*)&m_pMetaHost);
    if (FAILED(hr))
    {
        std::wcerr << L"CLRCreateInstance failed (0x" << std::hex << hr << L")" << std::endl;
        return hr;
    }

    hr = m_pMetaHost->GetRuntime(L"v4.0.30319", IID_ICLRRuntimeInfo, (LPVOID*)&m_pRuntimeInfo);
    if (FAILED(hr))
    {
        std::wcerr << L"GetRuntime(v4.0.30319) failed (0x" << std::hex << hr << L")" << std::endl;
        m_pMetaHost->Release();
        m_pMetaHost = nullptr;
        return hr;
    }

    BOOL fLoadable = FALSE;
    hr = m_pRuntimeInfo->IsLoadable(&fLoadable);
    if (FAILED(hr) || !fLoadable)
    {
        std::wcerr << L"CLR runtime is not loadable (0x" << std::hex << hr << L")" << std::endl;
        m_pRuntimeInfo->Release();
        m_pRuntimeInfo = nullptr;
        m_pMetaHost->Release();
        m_pMetaHost = nullptr;
        return hr;
    }

    hr = m_pRuntimeInfo->GetInterface(
        CLSID_CLRRuntimeHost,
        IID_ICLRRuntimeHost,
        (LPVOID*)&m_pClrHost);

    if (FAILED(hr))
    {
        std::wcerr << L"GetInterface(CLRRuntimeHost) failed (0x" << std::hex << hr << L")" << std::endl;
        m_pRuntimeInfo->Release();
        m_pRuntimeInfo = nullptr;
        m_pMetaHost->Release();
        m_pMetaHost = nullptr;
        return hr;
    }

    hr = m_pClrHost->Start();
    if (FAILED(hr))
    {
        std::wcerr << L"CLR Start() failed (0x" << std::hex << hr << L")" << std::endl;
        m_pClrHost->Release();
        m_pClrHost = nullptr;
        m_pRuntimeInfo->Release();
        m_pRuntimeInfo = nullptr;
        m_pMetaHost->Release();
        m_pMetaHost = nullptr;
        return hr;
    }

    m_initialized = true;
    std::wcout << L"CLR initialized successfully." << std::endl;
    return S_OK;
}

static HRESULT TryDirectExecute(
    ICLRRuntimeHost* pClrHost,
    const std::wstring& assemblyPath,
    const std::wstring& argument,
    DWORD& dwReturn)
{
    struct { const wchar_t* type; const wchar_t* method; } candidates[] = {
        { L"Program", L"Main" },
        { L"App", L"Main" },
        { L"Startup", L"Main" },
        { L"Module", L"Main" },
    };

    for (auto& c : candidates)
    {
        dwReturn = 0;
        HRESULT hr = pClrHost->ExecuteInDefaultAppDomain(
            assemblyPath.c_str(), c.type, c.method, argument.c_str(), &dwReturn);
        if (SUCCEEDED(hr))
            return hr;
    }
    return E_FAIL;
}

//----------------------------------------------------------------------
// In-memory loading via mscorlib COM interop (no disk write)
//
// Flow:
//   1. Get _AppDomain from running CLR via ICorRuntimeHost
//   2. Call _AppDomain.Load_3(SAFEARRAY(BYTE)) with embedded Loader DLL
//   3. Get _Assembly*, get "Loader" type via GetType_2
//   4. Call Loader.Run(target) via _Type::InvokeMember_3
//----------------------------------------------------------------------

HRESULT CLRHost::ExecuteFromMemory(
    const std::wstring& assemblyPath,
    const std::wstring& argument,
    DWORD& dwReturn)
{
    dwReturn = (DWORD)-1;
    HRESULT hr;

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ICorRuntimeHost* pCorHost = nullptr;
    hr = m_pRuntimeInfo->GetInterface(
        CLSID_CorRuntimeHost,
        IID_ICorRuntimeHost,
        (LPVOID*)&pCorHost);
    if (FAILED(hr))
    {
        std::wcerr << L"[InMem] GetInterface(CorRuntimeHost) failed (0x"
            << std::hex << hr << L")" << std::endl;
        return hr;
    }

    IUnknown* pDomainUnk = nullptr;
    hr = pCorHost->GetDefaultDomain(&pDomainUnk);
    pCorHost->Release();
    if (FAILED(hr))
    {
        std::wcerr << L"[InMem] GetDefaultDomain failed (0x"
            << std::hex << hr << L")" << std::endl;
        return hr;
    }

    _AppDomain* pAppDomainRaw = nullptr;
    hr = pDomainUnk->QueryInterface(__uuidof(_AppDomain), (void**)&pAppDomainRaw);
    pDomainUnk->Release();
    if (FAILED(hr) || !pAppDomainRaw)
    {
        std::wcerr << L"[InMem] QI(_AppDomain) failed (0x"
            << std::hex << hr << L")" << std::endl;
        return hr;
    }
    _AppDomainPtr pAppDomain;
    pAppDomain.Attach(pAppDomainRaw);

    SAFEARRAY* pSa = SafeArrayCreateVector(VT_UI1, 0, g_ManagedLoaderDllSize);
    if (!pSa)
    {
        std::wcerr << L"[InMem] SafeArrayCreate failed" << std::endl;
        return E_OUTOFMEMORY;
    }

    void* pRaw;
    SafeArrayAccessData(pSa, &pRaw);
    memcpy(pRaw, g_ManagedLoaderDll, g_ManagedLoaderDllSize);
    SafeArrayUnaccessData(pSa);

    _Assembly* pAssemblyRaw = nullptr;
    hr = pAppDomain->Load_3(pSa, &pAssemblyRaw);
    SafeArrayDestroy(pSa);
    if (FAILED(hr) || !pAssemblyRaw)
    {
        std::wcerr << L"[InMem] _AppDomain.Load_3 failed (0x"
            << std::hex << hr << L")" << std::endl;
        return hr;
    }
    _AssemblyPtr pAssembly;
    pAssembly.Attach(pAssemblyRaw);

    _Type* pTypeRaw = nullptr;
    hr = pAssembly->GetType_2(SysAllocString(L"Loader"), &pTypeRaw);
    if (FAILED(hr) || !pTypeRaw)
    {
        std::wcerr << L"[InMem] GetType_2(Loader) failed (0x"
            << std::hex << hr << L")" << std::endl;
        return hr;
    }
    _TypePtr pType;
    pType.Attach(pTypeRaw);

    std::wstring combinedArg = assemblyPath + L"|" + argument;

    SAFEARRAY* pArgs = SafeArrayCreateVector(VT_VARIANT, 0, 1);
    {
        VARIANT vElem;
        V_VT(&vElem) = VT_BSTR;
        V_BSTR(&vElem) = SysAllocString(combinedArg.c_str());
        long idx = 0;
        SafeArrayPutElement(pArgs, &idx, &vElem);
        VariantClear(&vElem);
    }

    VARIANT vNull;
    V_VT(&vNull) = VT_NULL;

    VARIANT resultInvoke;
    VariantInit(&resultInvoke);

    hr = pType->InvokeMember_3(
        SysAllocString(L"Run"),
        (enum BindingFlags)(BindingFlags_InvokeMethod | BindingFlags_Static | BindingFlags_Public),
        nullptr,
        vNull,
        pArgs,
        &resultInvoke);

    SafeArrayDestroy(pArgs);

    if (FAILED(hr))
    {
        std::wcerr << L"[InMem] InvokeMember_3(Run) failed (0x"
            << std::hex << hr << L")" << std::endl;
        return hr;
    }

    if (resultInvoke.vt == VT_I4)
        dwReturn = resultInvoke.lVal;
    else if (resultInvoke.vt == VT_UI4)
        dwReturn = resultInvoke.ulVal;
    else if (resultInvoke.vt == VT_I8)
        dwReturn = (DWORD)resultInvoke.llVal;

    VariantClear(&resultInvoke);
    return S_OK;
}

HRESULT CLRHost::ExecuteAssembly(
    const std::wstring& assemblyPath,
    const std::wstring& argument)
{
    if (!m_initialized)
    {
        HRESULT hr = Initialize();
        if (FAILED(hr))
            return hr;
    }

    DWORD dwReturn = 0;
    HRESULT hr = TryDirectExecute(m_pClrHost, assemblyPath, argument, dwReturn);
    if (SUCCEEDED(hr))
    {
        std::wcout << L"Return value: " << dwReturn << std::endl;
        return hr;
    }

    hr = ExecuteFromMemory(assemblyPath, argument, dwReturn);
    if (SUCCEEDED(hr))
    {
        std::wcout << L"Return value: " << dwReturn << std::endl;
        return hr;
    }

    std::wcerr << L"Failed to execute assembly." << std::endl;
    return E_FAIL;
}

HRESULT CLRHost::Shutdown()
{
    if (m_pClrHost)
    {
        m_pClrHost->Stop();
        m_pClrHost->Release();
        m_pClrHost = nullptr;
    }

    if (m_pRuntimeInfo)
    {
        m_pRuntimeInfo->Release();
        m_pRuntimeInfo = nullptr;
    }

    if (m_pMetaHost)
    {
        m_pMetaHost->Release();
        m_pMetaHost = nullptr;
    }

    m_initialized = false;
    return S_OK;
}
