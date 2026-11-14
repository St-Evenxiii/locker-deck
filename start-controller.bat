@echo off
echo Starting LOCKER // DECK Web Bluetooth Controller on http://localhost:8080 ...
start "" "http://localhost:8080"
python -m http.server 8080 --directory "%~dp0web"
