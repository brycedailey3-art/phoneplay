@echo off
REM Install PhonePlay.bat — installs "PhonePlay v3.vst3" into the system VST3 folder.
REM Run from the unzipped phoneplay-v3.zip folder. Requests admin if needed.
set "SRC=%~dp0PhonePlay v3.vst3"
set "DST=C:\Program Files\Common Files\VST3"
if not exist "%SRC%" (
    echo ERROR: "PhonePlay v3.vst3" was not found next to this file.
    echo Unzip phoneplay-v3.zip first, then run this file from that folder.
    pause
    exit /b 1
)
REM Ask for admin rights if we don't have them.
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -Command "Start-Process '%~f0' -Verb RunAs"
    exit /b
)
for /d %%D in ("%DST%\PhonePlay v*.vst3") do (
    echo Removing old %%~nxD
    rmdir /s /q "%%D"
)
echo Copying "PhonePlay v3.vst3" to %DST%
xcopy /e /i /y "%SRC%" "%DST%\PhonePlay v3.vst3" >nul
echo Done. Rescan plugins in Studio One.
pause
