$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$qt = 'C:/Qt/6.10.0/mingw_64'
$mingw = 'C:/Qt/Tools/mingw1310_64/bin'
$env:PATH = "$mingw;$qt/bin;$env:PATH"
$env:QT_QPA_PLATFORM = 'offscreen'
$env:QT_PLUGIN_PATH = "$qt/plugins"
$out = Join-Path $root 'build/tests/process-actions'
New-Item -ItemType Directory -Force -Path $out | Out-Null
& 'C:/Qt/Tools/CMake_64/bin/cmake.exe' --build (Join-Path $root 'build-cmake') --parallel 3
if ($LASTEXITCODE -ne 0) { throw 'Application build failed' }
$objects = @(Get-ChildItem (Join-Path $root 'build-cmake/CMakeFiles/Flowbit.dir') -Recurse -Filter '*.obj' |
    Where-Object { $_.Name -notin @('main.cpp.obj', 'app.rc.obj', 'connectionspage.cpp.obj') } |
    ForEach-Object FullName)
$wd = Join-Path $root 'third_party/WinDivert/WinDivert-2.2.2-A'
$exe = Join-Path $out 'test_process_actions.exe'
& "$mingw/g++.exe" -std=c++17 -O1 -fno-access-control -DQT_WIDGETS_LIB -DQT_GUI_LIB -DQT_CORE_LIB `
    "-I$root/src" "-I$wd/include" "-I$qt/include" "-I$qt/include/QtCore" "-I$qt/include/QtGui" `
    "-I$qt/include/QtWidgets" "-I$qt/include/QtTest" "$root/tools/test_process_actions.cpp" @objects `
    "-L$qt/lib" "-L$wd/x64" -lQt6Test -lQt6Svg -lQt6Network -lQt6Widgets -lQt6Gui -lQt6Core -lwindivert `
    -liphlpapi -lws2_32 -ladvapi32 -ltdh -lwintrust -lcrypt32 -ldwmapi -lpsapi `
    -lshell32 -luser32 -lwinmm -o $exe
if ($LASTEXITCODE -ne 0) { throw 'Process action tests failed to compile' }
Copy-Item -LiteralPath "$wd/x64/WinDivert.dll" -Destination $out -Force
& $exe
exit $LASTEXITCODE
