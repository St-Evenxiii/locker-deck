@echo off
title Door Display Studio (http://localhost:8090)
echo Starting local web server for DOOR // NOTICE Studio on http://localhost:8090 ...
start "" "http://localhost:8090"
python -m http.server 8090 --directory "%~dp0door-web"
