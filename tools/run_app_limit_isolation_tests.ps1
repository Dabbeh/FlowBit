$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$qt = 'C:/Qt/6.10.0/mingw_64'
$mingw = 'C:/Qt/Tools/mingw1310_64/bin'
$env:PATH = "$mingw;$qt/bin;$env:PATH"
$out = Join-Path $root 'build/tests/app-limit-isolation'
New-Item -ItemType Directory -Force -Path $out | Out-Null

& 'C:/Qt/Tools/CMake_64/bin/cmake.exe' --build (Join-Path $root 'build-cmake') --parallel 3
if ($LASTEXITCODE -ne 0) { throw 'Application build failed' }

# The fixture includes the production engine with driver calls redirected into
# memory. Access control is relaxed only for this test to inspect queue state.
$objects = @(Get-ChildItem (Join-Path $root 'build-cmake/CMakeFiles/Flowbit.dir') -Recurse -Filter '*.obj' |
    Where-Object { $_.Name -notin @('main.cpp.obj', 'app.rc.obj', 'applimitengine.cpp.obj') } |
    ForEach-Object FullName)
$wd = Join-Path $root 'third_party/WinDivert/WinDivert-2.2.2-A'
$exe = Join-Path $out 'test_app_limit_isolation.exe'
& "$mingw/g++.exe" -std=c++17 -O1 -fno-access-control -DQT_WIDGETS_LIB -DQT_GUI_LIB -DQT_CORE_LIB `
    "-I$root/src" "-I$wd/include" "-I$qt/include" "-I$qt/include/QtCore" `
    "-I$qt/include/QtGui" "-I$qt/include/QtWidgets" "$root/tools/test_app_limit_isolation.cpp" @objects `
    "-L$qt/lib" "-L$wd/x64" -lQt6Svg -lQt6Network -lQt6Widgets -lQt6Gui -lQt6Core -lwindivert `
    -liphlpapi -lws2_32 -ladvapi32 -ltdh -lwintrust -lcrypt32 -ldwmapi -lpsapi `
    -lshell32 -luser32 -lwinmm -o $exe
if ($LASTEXITCODE -ne 0) { throw 'Isolation test failed to compile' }
Copy-Item -LiteralPath "$wd/x64/WinDivert.dll" -Destination $out -Force
& $exe
exit $LASTEXITCODE
