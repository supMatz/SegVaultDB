@echo off
rem Scarica PHP per Windows (Non Thread Safe, x64) nella cartella php accanto a SegVault e ne controlla lo
rem SHA-256 pubblicato in releases.json di windows.php.net: uno zip alterato viene cancellato, non estratto.
rem   get-php.cmd          il piu' recente fra 8.5, 8.4 e 8.3, in php\
rem   get-php.cmd 8.3      quella versione in php\8.3 (compare nel menu PHP di ogni sito)
rem Usa PowerShell e tar, presenti in Windows 10 e 11.
setlocal
cd /d "%~dp0"
set "VER=%~1"
if "%VER%"=="" (set "DEST=php") else (set "DEST=php\%VER%")
if exist "%DEST%\php-cgi.exe" (
  echo PHP is already in the %DEST% folder.
  goto :eof
)
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$ErrorActionPreference='Stop'; [Net.ServicePointManager]::SecurityProtocol='Tls12';" ^
  "$base='https://downloads.php.net/~windows/releases/';" ^
  "$rel=Invoke-RestMethod ($base+'releases.json');" ^
  "$want=if ('%VER%') { @('%VER%') } else { @('8.5','8.4','8.3') };" ^
  "$pick=$null; foreach ($v in $want) { $r=$rel.$v; if (-not $r) { continue };" ^
  "  foreach ($p in $r.PSObject.Properties) { if ($p.Name -like 'nts-*-x64' -and $p.Value.zip.path -match '^php-[A-Za-z0-9._-]+\.zip$' -and $p.Value.zip.sha256 -match '^[0-9a-fA-F]{64}$') { $pick=$p.Value.zip; $full=$r.version; break } };" ^
  "  if ($pick) { break } };" ^
  "if (-not $pick) { Write-Host 'This PHP version is not in the list of Windows releases.'; exit 2 };" ^
  "Write-Host ('Downloading PHP '+$full+' ...');" ^
  "Invoke-WebRequest -UseBasicParsing ($base+$pick.path) -OutFile 'php.zip';" ^
  "$h=(Get-FileHash -Algorithm SHA256 'php.zip').Hash;" ^
  "if ($h -ne $pick.sha256.ToUpper()) { Remove-Item 'php.zip'; Write-Host 'The download does not match its published SHA-256 checksum and was deleted (damaged or tampered with).'; exit 3 };" ^
  "Write-Host 'SHA-256 verified.'"
if errorlevel 1 goto :fail
if not exist php mkdir php
if not exist "%DEST%" mkdir "%DEST%"
tar -xf php.zip -C "%DEST%"
del php.zip
echo.
echo PHP is in the %DEST% folder. Start SegVault: it finds PHP by itself and turns on the usual
echo extensions (mysqli, pdo_mysql, openssl, mbstring, curl, gd, intl, zip). HTTPS uses the
echo OpenSSL that comes with PHP.
goto :eof
:fail
echo.
echo Could not download PHP. Get the "Non Thread Safe" x64 zip from https://windows.php.net/download/
echo and extract it into the %DEST% folder next to segvault.exe.
exit /b 1
