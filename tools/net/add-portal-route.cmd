@echo off
set LOG=%~dp0route.log
echo ==== %DATE% %TIME% ==== > "%LOG%"
route add 10.11.0.0 mask 255.255.0.0 10.40.0.1 >> "%LOG%" 2>&1
route -p add 10.11.0.0 mask 255.255.0.0 10.40.0.1 >> "%LOG%" 2>&1
route print -4 | findstr /C:"10.11" >> "%LOG%" 2>&1
echo ROUTE_DONE >> "%LOG%"
