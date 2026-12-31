@echo off
setlocal
cd /d "%~dp0" || exit /b 1
if not exist bin\Release\ mkdir bin\Release || exit /b 1
if not exist obj\Release\ mkdir obj\Release || exit /b 1

cl /nologo /std:c++20 /EHsc /O2 /MD /W4 /WX /guard:cf /LD /Foobj\Release\ ^
    WoWDx12Buffers.cpp client.cpp slots.cpp bcrypt.lib version.lib dxcore.lib ^
    /link /MACHINE:X64 /guard:cf /DYNAMICBASE /NXCOMPAT ^
    /OUT:bin\Release\WoWDx12Buffers.asi /IMPLIB:obj\Release\WoWDx12Buffers.lib
if errorlevel 1 exit /b 1
copy /y WoWDx12Buffers.profiles bin\Release\ >nul || exit /b 1
copy /y WoWDx12Buffers.ini bin\Release\ >nul || exit /b 1
