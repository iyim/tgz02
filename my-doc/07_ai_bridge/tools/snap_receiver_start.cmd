@echo off
rem T9-60: start the snapshot receiver at logon (pythonw = no console window)
set PY=C:\Program Files\Python311\pythonw.exe
set SCRIPT=D:\tgz02\OS\system\my-doc\07_ai_bridge\tools\snap_receiver.py
set DEST=D:\tgz02\snaps
if not exist "%DEST%" mkdir "%DEST%"
start "" "%PY%" "%SCRIPT%" --dir "%DEST%" --port 8849 --token 58344693635084a9c3b4cc1b