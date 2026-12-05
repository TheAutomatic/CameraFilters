# Sequential range downloader for the w64devkit release: 8MB chunks with
# retries, immune to proxies that kill long-lived connections.
param(
    [string]$Url = 'https://github.com/skeeto/w64devkit/releases/download/v2.11.0/w64devkit-x64-2.11.0.7z.exe',
    [string]$Out = (Join-Path $PSScriptRoot 'w64devkit-x64-2.11.0.7z.exe'),
    [long]$TotalSize = 68801240,
    [long]$Chunk = 8MB
)
$dir = Split-Path $Out -Parent
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$tmp = Join-Path $dir 'w64devkit.parts'
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

$idx = 0
$start = 0
while ($start -lt $TotalSize) {
    $end = [Math]::Min($start + $Chunk - 1, $TotalSize - 1)
    $part = Join-Path $tmp ("part{0:D3}.bin" -f $idx)
    $need = $end - $start + 1
    if (-not (Test-Path $part) -or (Get-Item $part).Length -ne $need) {
        $ok = $false
        for ($t = 0; $t -lt 12 -and -not $ok; $t++) {
            curl.exe -sS -L --http1.1 --connect-timeout 20 --max-time 300 -r "$start-$end" -o $part $Url
            if ($LASTEXITCODE -eq 0 -and (Test-Path $part) -and (Get-Item $part).Length -eq $need) { $ok = $true }
            else { Write-Host "chunk $idx attempt $t failed, retrying..."; Start-Sleep -Seconds 3 }
        }
        if (-not $ok) { Write-Host "chunk $idx failed permanently"; exit 1 }
    }
    Write-Host ("chunk {0} ok ({1:N1} MB)" -f $idx, ($need / 1MB))
    $start = $end + 1
    $idx++
}

$fs = [System.IO.File]::Create($Out)
try {
    for ($i = 0; $i -lt $idx; $i++) {
        $part = Join-Path $tmp ("part{0:D3}.bin" -f $i)
        $bytes = [System.IO.File]::ReadAllBytes($part)
        $fs.Write($bytes, 0, $bytes.Length)
    }
} finally { $fs.Close() }
$h = (Get-FileHash $Out -Algorithm SHA256).Hash.ToLower()
Write-Host "size: $((Get-Item $Out).Length)"
Write-Host "sha256: $h"
Write-Host 'expect: 54c2bb9962e8a30c8270e34c5efc3d5fee579f53087fa7d435b95fbba2af7b2b'
if ($h -eq '54c2bb9962e8a30c8270e34c5efc3d5fee579f53087fa7d435b95fbba2af7b2b') {
    Write-Host 'HASH OK'
} else {
    Write-Host 'HASH MISMATCH'
    Remove-Item -Force -ErrorAction SilentlyContinue $Out
    exit 1
}
