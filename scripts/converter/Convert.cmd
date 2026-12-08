@echo off
rem Makes the Duskbloods PC port from YOUR OWN game on this PC (scripts\converter\agconvert.py, frozen).
rem The game's code is turned into C and compiled here; nothing of the game is sent anywhere.
setlocal
cd /d "%~dp0"
set "TOOL=%~dp0converter\agconvert\agconvert.exe"
if not exist "%TOOL%" ( echo The converter folder is incomplete: unpack the whole zip again. & pause & exit /b 1 )

set "GAME="
if exist "%~dp0converter\game.txt" set /p GAME=<"%~dp0converter\game.txt"
if not defined GAME if exist "%~dp0..\THE DUSKBLOODS NETWORK TEST VER\base\exefs\main" set "GAME=%~dp0..\THE DUSKBLOODS NETWORK TEST VER"
if not defined GAME if exist "%~dp0..\user\beta\game.txt" set /p GAME=<"%~dp0..\user\beta\game.txt"
:ask
if not defined GAME (
  echo Where is your game? Paste the full path of the folder "THE DUSKBLOODS NETWORK TEST VER"
  echo ^(the one that holds base\exefs\main^), then press Enter.
  set /p "GAME=Game folder: "
)
if not defined GAME ( echo No game given. & pause & exit /b 1 )
set "GAME=%GAME:"=%"
"%TOOL%" --game "%GAME%" --check-only
if errorlevel 1 ( set "GAME=" & del "%~dp0converter\game.txt" 2>nul & goto ask )
> "%~dp0converter\game.txt" echo %GAME%

echo.
echo Making the PC port. Your PC stays usable meanwhile; you can close this window at any time and start this
echo file again later: it carries on where it stopped.
echo.
"%TOOL%" --game "%GAME%" --play-cmd
set "CODE=%errorlevel%"
echo.
if "%CODE%"=="0" ( echo Done. Start the game with "Play Duskbloods PC.cmd" in the game folder. ) else ( echo Stopped with code %CODE%. Start this file again to carry on, or send converter_state.json to the organiser. )
pause
exit /b %CODE%
