# Downloads Dear ImGui (pinned release) into third_party\imgui (gitignored): core sources + the Win32 and DX11 backends.
# Bumping the tag means rebuilding BOTH dlls and restarting ATS: host and core share one ImGuiContext, so their ImGui
# versions must match exactly (docs/14).
$ErrorActionPreference = 'Stop'
$tag = 'v1.92.9b'
$root = Split-Path -Parent $PSScriptRoot
$dest = Join-Path $root 'third_party\imgui'
$stamp = Join-Path $dest 'VERSION.txt'
if ((Test-Path $stamp) -and ((Get-Content $stamp -Raw).Trim() -eq $tag)) { Write-Host "imgui $tag already present: $dest"; exit 0 }
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("imgui_" + [guid]::NewGuid())
New-Item -ItemType Directory -Force $tmp | Out-Null
$zip = Join-Path $tmp 'imgui.zip'
Invoke-WebRequest "https://github.com/ocornut/imgui/archive/refs/tags/$tag.zip" -OutFile $zip
Expand-Archive $zip -DestinationPath (Join-Path $tmp 'x')
$src = Get-ChildItem (Join-Path $tmp 'x') -Directory | Select-Object -First 1
if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
New-Item -ItemType Directory -Force (Join-Path $dest 'backends') | Out-Null
foreach ($f in 'imgui.cpp', 'imgui.h', 'imgui_internal.h', 'imgui_draw.cpp', 'imgui_tables.cpp', 'imgui_widgets.cpp',
                'imgui_demo.cpp', 'imconfig.h', 'imstb_rectpack.h', 'imstb_textedit.h', 'imstb_truetype.h', 'LICENSE.txt') {
    Copy-Item (Join-Path $src.FullName $f) $dest
}
foreach ($f in 'imgui_impl_dx11.cpp', 'imgui_impl_dx11.h', 'imgui_impl_win32.cpp', 'imgui_impl_win32.h') {
    Copy-Item (Join-Path $src.FullName "backends\$f") (Join-Path $dest 'backends')
}
Set-Content $stamp $tag
Remove-Item -Recurse -Force $tmp
Write-Host "imgui $tag installed to $dest"
