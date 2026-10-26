@echo off
rem ===========================================================================
rem  Provision LLM Engine launcher -- starts provision-server in router mode
rem  with the admin panel on.  This is the Windows equivalent of
rem  docker-dual/entrypoint.sh.  Closing this console window stops the server.
rem
rem  The install ships no model weights.  Everything the server writes lives
rem  under %ProgramData%\ProvisionLLM (kept on uninstall):
rem    models.ini     the router preset (edit it, then restart this launcher)
rem    models\        files named by models.ini (./models/<file>.gguf)
rem    models\hf      models downloaded from the admin panel (LLAMA_CACHE)
rem    models\local   models uploaded in the admin panel or dropped in by hand
rem    admin\         admin key (admin.key) and admin settings
rem    *.lic, counter.dat ...   license state
rem ===========================================================================
setlocal

rem --- knobs (override by editing here) --------------------------------------
rem PORT         : HTTP port for API + WebUI + admin panel
rem HOST         : 127.0.0.1 = local only.  Set 0.0.0.0 to expose on the LAN
rem                (then also allow provision-server.exe through Windows Firewall;
rem                the admin panel is then reachable from the LAN too, guarded
rem                by the admin key only, over plain http).
rem MODELS_MAX   : how many models stay loaded at once
rem                2 = e.g. chat + embeddings resident (fits 11 GB GTX 1080 Ti)
rem                1 = swap between requests (~+1-5 s on switch, less VRAM)
set "PORT=8080"
set "HOST=127.0.0.1"
set "MODELS_MAX=2"
rem --------------------------------------------------------------------------

set "APP=%~dp0"
set "DATA=%ProgramData%\ProvisionLLM"
if "%ProgramData%"=="" set "DATA=C:\ProgramData\ProvisionLLM"
set "MODELS_ROOT=%DATA%\models"
set "MODELS_CONFIG=%DATA%\models.ini"
set "PRESET_RUN=%TEMP%\provision-llm-models.ini"

if not exist "%APP%provision-server.exe" goto :no_exe

rem The installer creates these; recreate them if they were deleted.
if not exist "%MODELS_ROOT%\hf" mkdir "%MODELS_ROOT%\hf" 2>nul
if not exist "%MODELS_ROOT%\local" mkdir "%MODELS_ROOT%\local" 2>nul
if not exist "%MODELS_CONFIG%" copy /y "%APP%models.ini" "%MODELS_CONFIG%" >nul 2>nul
if not exist "%MODELS_CONFIG%" set "MODELS_CONFIG=%APP%models.ini"
if not exist "%MODELS_CONFIG%" goto :no_config

rem Admin panel (http://HOST:PORT/#/admin).  The key is generated on the
rem first start into %DATA%\admin\admin.key (readable by this account and
rem the Administrators only); Start menu -> "... Admin key" opens it.
set "PROVISION_ADMIN=1"
rem Downloads from the admin panel go here, unless LLAMA_CACHE is set already.
if "%LLAMA_CACHE%"=="" set "LLAMA_CACHE=%MODELS_ROOT%\hf"

rem Relative paths in models.ini resolve from here, in the server as well.
cd /d "%DATA%"
if errorlevel 1 goto :no_data

title Provision LLM Engine  -  http://%HOST%:%PORT%/
echo ===========================================================================
echo  Provision LLM Engine (provision-server router)
echo  WebUI / API  : http://%HOST%:%PORT%/
echo  Admin panel  : http://%HOST%:%PORT%/#/admin
echo  Admin key    : %DATA%\admin\admin.key
echo  Models       : %MODELS_ROOT%\local  (or add them in the admin panel)
echo  Preset       : %MODELS_CONFIG%
echo  MODELS_MAX   : %MODELS_MAX%   (edit ProvisionLLM_launcher.bat to change)
echo  Stop         : close this window or press Ctrl+C
echo ===========================================================================
echo.

rem Leave out the preset models whose file is missing (see prepare-preset.ps1);
rem if that step fails, the preset is used as it is.
set "PRESET=%MODELS_CONFIG%"
powershell -NoProfile -ExecutionPolicy Bypass -File "%APP%prepare-preset.ps1" -In "%MODELS_CONFIG%" -Out "%PRESET_RUN%"
if not errorlevel 1 set "PRESET=%PRESET_RUN%"

"%APP%provision-server.exe" ^
    --host %HOST% ^
    --port %PORT% ^
    --models-preset "%PRESET%" ^
    --models-max %MODELS_MAX% ^
    --models-dir "%MODELS_ROOT%\local"

echo.
echo [launcher] provision-server exited (code %ERRORLEVEL%). Press any key to close.
pause >nul
endlocal
exit /b 0

:no_exe
echo [launcher] ERROR: provision-server.exe not found next to this script.
echo [launcher] The installation looks incomplete -- reinstall Provision LLM Engine.
pause
exit /b 1

:no_config
echo [launcher] ERROR: no models.ini, neither in %DATA% nor in the install folder.
pause
exit /b 1

:no_data
echo [launcher] ERROR: cannot open %DATA%.
pause
exit /b 1
