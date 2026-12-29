@echo off
net session >nul 2>&1 || (echo Run as Administrator & pause & exit /b 1)
set /p WIN=Windows partition letter of the phone (example X): 
dism /image:%WIN%:\ /get-drivers /format:table | findstr /i vincetouch
set /p OEM=Type the oemNN.inf name shown above: 
dism /image:%WIN%:\ /remove-driver /driver:%OEM%
pause
