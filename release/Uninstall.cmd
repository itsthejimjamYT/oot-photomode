@echo off
rem Takes photomode's loader (winmm.dll + pm_loader.txt) out of every game folder it set itself up in.
cd /d "%~dp0"
"Legend Of Zelda OOT Remake Photomode.exe" --uninstall
pause
