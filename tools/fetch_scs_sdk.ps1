# Downloads the official SCS telemetry SDK (headers only are used) into third_party\scs_sdk (gitignored).
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$dest = Join-Path $root 'third_party\scs_sdk'
if (Test-Path (Join-Path $dest 'include\scssdk_telemetry.h')) { Write-Host "SDK already present: $dest"; exit 0 }
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("scs_sdk_" + [guid]::NewGuid())
New-Item -ItemType Directory -Force $tmp | Out-Null
$zip = Join-Path $tmp 'scs_sdk_1_14.zip'
Invoke-WebRequest 'https://download.eurotrucksimulator2.com/scs_sdk_1_14.zip' -OutFile $zip
Expand-Archive $zip -DestinationPath (Join-Path $tmp 'x')
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item -Recurse (Join-Path $tmp 'x\include') $dest
Remove-Item -Recurse -Force $tmp
Write-Host "SDK headers installed to $dest"
