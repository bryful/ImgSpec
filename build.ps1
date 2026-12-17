# Build ImgSpec.exe on Windows.
# Tries, in order: cl.exe (PATH), Visual Studio via vswhere, g++ (MinGW),
# clang++ (LLVM). Note: a prebuilt ImgSpec.exe is included in the zip,
# so building is only needed if you changed the source.
$ErrorActionPreference = "Continue"
Set-Location $PSScriptRoot
$src = "src\imgspec.cpp"

function Test-Built {
    if ($LASTEXITCODE -eq 0 -and (Test-Path ".\ImgSpec.exe")) {
        Write-Host "Built: $PSScriptRoot\ImgSpec.exe"
        & .\ImgSpec.exe --version
        exit 0
    }
}

# 1. cl.exe already in PATH (Developer Prompt etc.)
if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
    Write-Host "Building with cl.exe ..."
    cl /nologo /EHsc /std:c++17 /O2 /utf-8 /Fe:ImgSpec.exe $src
    Remove-Item -ErrorAction SilentlyContinue imgspec.obj
    Test-Built
    Write-Host "cl.exe failed, trying other compilers..."
}

# 2. Visual Studio installed but not in PATH: locate it with vswhere.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -property installationPath
    if ($vsPath) {
        $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $vcvars) {
            Write-Host "Building with Visual Studio ($vsPath) ..."
            cmd /c "`"$vcvars`" >nul && cl /nologo /EHsc /std:c++17 /O2 /utf-8 /Fe:ImgSpec.exe $src"
            Remove-Item -ErrorAction SilentlyContinue imgspec.obj
            Test-Built
            Write-Host "Visual Studio build failed, trying other compilers..."
        }
    }
}

# 3. g++ (MinGW-w64 / MSYS2). -municode is required for wmain.
$gppCandidates = @("g++.exe",
    "C:\msys64\ucrt64\bin\g++.exe",
    "C:\msys64\mingw64\bin\g++.exe",
    "C:\mingw64\bin\g++.exe")
foreach ($gpp in $gppCandidates) {
    $found = if ($gpp -eq "g++.exe") { Get-Command g++.exe -ErrorAction SilentlyContinue }
             elseif (Test-Path $gpp) { $gpp }
    if ($found) {
        Write-Host "Building with g++ ($gpp) ..."
        & $gpp -std=c++17 -O2 -static -municode -o ImgSpec.exe $src
        Test-Built
        Write-Host "g++ failed, trying other compilers..."
        break
    }
}

# 4. clang++ (LLVM). Needs the MSVC STL / Windows SDK, or a MinGW target.
$clangCandidates = @("clang++.exe", "C:\Program Files\LLVM\bin\clang++.exe")
foreach ($clang in $clangCandidates) {
    $found = if ($clang -eq "clang++.exe") { Get-Command clang++.exe -ErrorAction SilentlyContinue }
             elseif (Test-Path $clang) { $clang }
    if ($found) {
        Write-Host "Building with clang++ ($clang) ..."
        $target = & $clang -dumpmachine
        if ($target -match "mingw") {
            & $clang -std=c++17 -O2 -static -municode -o ImgSpec.exe $src
        } else {
            & $clang -std=c++17 -O2 -o ImgSpec.exe $src
        }
        Test-Built
        Write-Host "clang++ failed."
        break
    }
}

Write-Host ""
Write-Host "No working C++ compiler was found."
Write-Host "You do not need to build: a prebuilt ImgSpec.exe is included."
Write-Host "To build from source, install one of:"
Write-Host "  - Visual Studio Build Tools (C++ workload)"
Write-Host "  - MSYS2 / MinGW-w64 (g++)"
exit 1
