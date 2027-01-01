# Downloads the official SCS telemetry SDK (headers only are used) into third_party\scs_sdk (gitignored).
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$dest = Join-Path $root 'third_party\scs_sdk'
if (Test-Path (Join-Path $dest 'include\scssdk_telemetry.h')) { Write-Host "SDK already present: $dest"; exit 0 }
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("scs_sdk_" + [guid]::NewGuid())
New-Item -ItemType Directory -Force $tmp | Out-Null
$zip = Join-Path $tmp 'scs_sdk_1_14.zip'
Invoke-WebRequest 'https://download.eurotrucksimulator2.com/scs_sdk_1_14.zip' -OutFile $zip
if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne 'c6c1f7376b7324994d9f9c567f3c4141fbbf305b6bf803bc4cfeef2437b2023a') { throw "the SCS SDK isn't the file we expect (SHA-256). Nothing was unpacked" }
Expand-Archive $zip -DestinationPath (Join-Path $tmp 'x')
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item -Recurse (Join-Path $tmp 'x\include') $dest
Remove-Item -Recurse -Force $tmp
Write-Host "SDK headers installed to $dest"
