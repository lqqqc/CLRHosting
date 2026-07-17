#pragma once

#include <Windows.h>
#include <metahost.h>
#include <mscoree.h>
#include <string>

#pragma comment(lib, "mscoree.lib")

class CLRHost
{
public:
    CLRHost();
    ~CLRHost();

    HRESULT Initialize();

    HRESULT ExecuteAssembly(
        const std::wstring& assemblyPath,
        const std::wstring& argument = L"");

    HRESULT Shutdown();

    bool IsInitialized() const { return m_initialized; }

private:
    ICLRMetaHost*    m_pMetaHost;
    ICLRRuntimeInfo* m_pRuntimeInfo;
    ICLRRuntimeHost* m_pClrHost;
    bool             m_initialized;

    HRESULT ExecuteFromMemory(
        const std::wstring& assemblyPath,
        const std::wstring& argument,
        DWORD& dwReturn);
};
