@echo off
rem Builds BotPackageCheck.exe (32-bit, like the game) into %%1 (default: %%TEMP%%\BotPackageCheck).
setlocal
set OUT=%~1
if "%OUT%"=="" set OUT=%TEMP%\BotPackageCheck
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
set R=%~dp0..\..
cl /nologo /O2 /EHsc /MT /W3 /DZ7_ST /D_CRT_SECURE_NO_WARNINGS /Fo"%OUT%\\" /Fe"%OUT%\BotPackageCheck.exe" "%~dp0main.cpp" "%R%\src\Game\ReplayAi\BotPackageFormat.cpp" "%R%\depends\miniz\miniz.c" "%R%\depends\lzma\LzmaEnc.c" "%R%\depends\lzma\LzmaDec.c" "%R%\depends\lzma\LzFind.c" "%R%\depends\lzma\LzFindOpt.c" "%R%\depends\lzma\CpuArch.c" /link /LARGEADDRESSAWARE
