@echo off
chcp 65001 >nul
setlocal enabledelayedexpansion

set VSWHERE="%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist %VSWHERE% (
    echo Error: Visual Studio not found.
    exit /b 1
)

for /f "usebackq tokens=*" %%i in (`%VSWHERE% -latest -products * -find VC\Auxiliary\Build\vcvarsall.bat`) do (
    set VCVARS=%%i
)

if not defined VCVARS (
    echo Error: Could not find vcvarsall.bat
    exit /b 1
)

set BUILD_DIR=%~dp0build

if exist "%BUILD_DIR%" rd /s /q "%BUILD_DIR%"
mkdir "%BUILD_DIR%"

echo === Setting up Visual Studio environment ===
call "%VCVARS%" x64

echo === Building ManagedLoader ===
dotnet build "%~dp0ManagedLoader\ManagedLoader.csproj" ^
    --configuration Release ^
    --output "%BUILD_DIR%\ManagedLoader" >nul

if %ERRORLEVEL% neq 0 (
    echo C# build failed.
    exit /b 1
)

echo === Updating ManagedLoaderData.h ===
powershell -NoProfile -Command ^
    "$b=[System.IO.File]::ReadAllBytes('%BUILD_DIR%\ManagedLoader\ManagedLoader.dll');" ^
    "$l=@();$l+='#pragma once';$l+='#include <Windows.h>';$l+='';" ^
    "$l+='static const BYTE g_ManagedLoaderDll[] = {';" ^
    "for($i=0;$i -lt $b.Length;$i+=12){" ^
    "  $c=$b[$i..[Math]::Min($i+11,$b.Length-1)];" ^
    "  $l+='  '+($c|%%{'0x{0:X2}'-f$_})-join','+','" ^
    "};" ^
    "$l+='};';$l+='static const DWORD g_ManagedLoaderDllSize = '+$b.Length+';';" ^
    "[System.IO.File]::WriteAllLines('%~dp0ManagedLoaderData.h',$l)" ^
    -ErrorAction Stop

if %ERRORLEVEL% neq 0 (
    echo Failed to generate ManagedLoaderData.h
    exit /b 1
)

echo === Building CLRHost.exe ===
cl /EHsc /std:c++17 /Fe"%BUILD_DIR%\CLRHost.exe" /Fo"%BUILD_DIR%\\" ^
    "%~dp0main.cpp" "%~dp0CLRHost.cpp" ^
    /link mscoree.lib oleaut32.lib ole32.lib

if %ERRORLEVEL% neq 0 (
    echo C++ build failed.
    exit /b 1
)

rd /s /q "%BUILD_DIR%\ManagedLoader"

echo.
echo === Build completed ===
echo.
echo Output: %BUILD_DIR%\CLRHost.exe  (single-file, no dependencies)
echo.
echo Usage:
echo   CLRHost.exe <托管程序集路径> [参数]
echo   CLRHost.exe <托管程序集路径> <类型名> <方法名> [参数]
