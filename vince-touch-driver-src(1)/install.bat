@echo off
net session >nul 2>&1 || (echo Run as Administrator & pause & exit /b 1)
set /p WIN=Windows partition letter of the phone (example X): 
set /p EFI=EFI partition letter of the phone (example S): 
if not exist %WIN%:\Windows\System32 (echo No Windows on %WIN%: & pause & exit /b 1)
if /i "%WIN%:"=="%SystemDrive%" (echo That is this PC, not the phone & pause & exit /b 1)
bcdedit /store %EFI%:\EFI\Microsoft\Boot\BCD /set {default} testsigning on || (pause & exit /b 1)
dism /image:%WIN%:\ /add-driver /driver:"%~dp0vincetouch.inf" /forceunsigned || (pause & exit /b 1)
echo Done.
pause
