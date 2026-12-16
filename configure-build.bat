@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64
if not exist "D:\mine\Aseprite-v1.3.18.6-Source\build" mkdir "D:\mine\Aseprite-v1.3.18.6-Source\build"
cd /d "D:\mine\Aseprite-v1.3.18.6-Source\build"
if "%~1"=="build" (
  ninja aseprite
) else (
  cmake -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLAF_BACKEND=skia -DSKIA_DIR=C:\deps\skia-m124 -DSKIA_LIBRARY_DIR=C:\deps\skia-m124\out\Release-x64 -DSKIA_LIBRARY=C:\deps\skia-m124\out\Release-x64\skia.lib ..
)
