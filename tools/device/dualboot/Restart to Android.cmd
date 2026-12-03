@echo off
rem r8s-woa dual boot: restart into Android (writes Android's boot and uh back, then restarts).
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process powershell -Verb RunAs -ArgumentList '-NoProfile','-ExecutionPolicy','Bypass','-File','\"%~dp0Restart-To-Android.ps1\"'"
