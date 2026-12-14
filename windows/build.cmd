@echo off
setlocal
cd /d "%~dp0"
set "CSC=%SystemRoot%\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
"%CSC%" /nologo /platform:x64 /target:library /out:Ws73eUsb.dll /optimize+ Usb.cs Boot.cs Radio.cs AclFlow.cs
if errorlevel 1 exit /b 1
"%CSC%" /nologo /platform:x64 /out:ws73e.exe /reference:Ws73eUsb.dll /optimize+ PairTest.cs Stress.cs Program.cs
if errorlevel 1 exit /b 1
