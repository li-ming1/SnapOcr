@echo off
setlocal
cd /d "%~dp0"

set "MSBUILD="
if defined MSBUILD_PATH if exist "%MSBUILD_PATH%" set "MSBUILD=%MSBUILD_PATH%"

if not defined MSBUILD (
  for %%E in (
    "%ProgramFiles%\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe"
    "%ProgramFiles%\Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\MSBuild.exe"
    "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\MSBuild\Current\Bin\MSBuild.exe"
    "%ProgramFiles%\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe"
    "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe"
    "D:\Program Files\MSBuild\Current\Bin\MSBuild.exe"
  ) do (
    if not defined MSBUILD if exist %%~E set "MSBUILD=%%~E"
  )
)

if not defined MSBUILD (
  where msbuild >nul 2>nul && for /f "delims=" %%I in ('where msbuild') do (
    if not defined MSBUILD set "MSBUILD=%%I"
  )
)

if not defined MSBUILD (
  echo MSBuild not found. Set MSBUILD_PATH or install Visual Studio Build Tools.
  exit /b 1
)

echo Using: %MSBUILD%
"%MSBUILD%" SnapOcr.vcxproj /p:Configuration=Release /p:Platform=x64 /t:Rebuild /m /v:minimal
set "ERR=%ERRORLEVEL%"
if not "%ERR%"=="0" (
  echo.
  echo Build failed with exit code %ERR%.
  exit /b %ERR%
)

set "OUT=x64\Release"
if not exist "%OUT%" mkdir "%OUT%"

echo.
echo Build succeeded: %OUT%\SnapOcr.exe
echo Place onnxruntime.dll + tiny_det.onnx + tiny_rec.onnx + ppocr_keys.txt next to the exe if missing.
exit /b 0
