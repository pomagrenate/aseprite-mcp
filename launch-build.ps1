$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{CommandLine='cmd /c D:\mine\Aseprite-v1.3.18.6-Source\run-build.bat'}
Write-Output "PID=$($r.ProcessId) RC=$($r.ReturnValue)"
