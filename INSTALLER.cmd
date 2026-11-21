@echo off
title HCE+PC-Saturn Installer
cd /d "%~dp0"
if exist ".venv\Scripts\python.exe" (
    ".venv\Scripts\python.exe" -B -m installer --gui
) else (
    python -B -m installer --gui
)
