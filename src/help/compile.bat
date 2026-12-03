@echo off
rem Builds sharepoint.chm for English and Czech into build\help\<language>\
rem Needs HTML Help Workshop (hhc.exe). Note: hhc.exe returns 1 on success.
setlocal

set HHCEXE=%LOCALAPPDATA%\Programs\HTML Help Workshop\hhc.exe
if not exist "%HHCEXE%" set HHCEXE=C:\Program Files (x86)\HTML Help Workshop\hhc.exe
if not exist "%HHCEXE%" (
  echo Unable to find HTML Help Workshop ^(hhc.exe^).
  endlocal
  exit /b 2
)

set OUTROOT=%~dp0..\..\build\help
set RC=0

for %%L in (english czech) do (
  pushd "%~dp0%%L"
  "%HHCEXE%" sharepoint.hhp
  if not exist sharepoint.chm (
    echo FAILED: %%L\sharepoint.chm was not created
    set RC=1
  ) else (
    if not exist "%OUTROOT%\%%L" mkdir "%OUTROOT%\%%L"
    move /y sharepoint.chm "%OUTROOT%\%%L\sharepoint.chm" >nul
    echo OK: %OUTROOT%\%%L\sharepoint.chm
  )
  popd
)

endlocal & exit /b %RC%
