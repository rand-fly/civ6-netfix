@echo off
chcp 65001 >nul
title Civ6 NetFix Uninstaller
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0uninstall.ps1" %*
echo.
pause
