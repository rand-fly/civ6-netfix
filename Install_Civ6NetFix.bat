@echo off
chcp 65001 >nul
title Civ6 NetFix Installer
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
echo.
pause
