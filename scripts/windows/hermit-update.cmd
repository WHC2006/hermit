@echo off
rem Update Hermit in this folder from the latest release.
rem   hermit-update [-Version 1.2.6]
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install_windows.ps1" -Prefix "%~dp0." %*
