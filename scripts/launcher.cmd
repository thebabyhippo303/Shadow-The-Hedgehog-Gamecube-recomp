@echo off
rem SPDX-License-Identifier: GPL-3.0-only
rem Open the launcher window on Windows (Python 3 from python.org, with tcl/tk).
where pyw >nul 2>nul && (start "" pyw -3 -I "%~dp0..\launcher\launcher.py" & exit /b 0)
where pythonw >nul 2>nul && (start "" pythonw -I "%~dp0..\launcher\launcher.py" & exit /b 0)
echo Python 3 is needed for the launcher: https://www.python.org/downloads/windows/
pause
exit /b 1
