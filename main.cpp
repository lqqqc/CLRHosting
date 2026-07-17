#include "CLRHost.h"
#include <iostream>

int wmain(int argc, wchar_t* argv[])
{
    if (argc != 2)
    {
        std::wcout << L"Usage: CLRHost.exe <assembly_path>" << std::endl;
        return 1;
    }

    CLRHost host;

    HRESULT hr = host.Initialize();
    if (FAILED(hr))
    {
        std::wcerr << L"Failed to initialize CLR." << std::endl;
        return 2;
    }

    hr = host.ExecuteAssembly(argv[1]);
    if (FAILED(hr))
    {
        std::wcerr << L"Failed to execute assembly." << std::endl;
        return 3;
    }

    return 0;
}
