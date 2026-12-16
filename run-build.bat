@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul
cd /d "D:\mine\Aseprite-v1.3.18.6-Source\build"
ninja aseprite > build_log.txt 2>&1
echo EXITCODE=%ERRORLEVEL% >> build_log.txt
