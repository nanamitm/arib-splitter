@setlocal
@cd /d "%~dp0"
@set "FAILED=0"
@regsvr32.exe "%~dp0ARIBAudio.ax" /u /s
@if errorlevel 1 set "FAILED=1"
@regsvr32.exe "%~dp0ARIBSplitter.ax" /u /s
@if errorlevel 1 set "FAILED=1"
@if "%FAILED%" NEQ "0" goto error
:success
@echo.
@echo.
@echo    Uninstallation succeeded.
@echo.
@pause >NUL
@endlocal & exit /b 0
:error
@echo.
@echo.
@echo    Uninstallation failed.
@echo.
@echo    You need to right click "Uninstall_ARIBSplitter_64.cmd" and choose "Run as administrator".
@echo.
@pause >NUL
@endlocal & exit /b 1
