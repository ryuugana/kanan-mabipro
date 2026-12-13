# Makes MabiCharSim_Standalone.html, the Character Simulator as one self-contained HTML file
# (works offline via folder picker AND connects live to Kanan when the game is running).
#   powershell -NoProfile -ExecutionPolicy Bypass -File make-standalone.ps1 [-Out <file>] [-Src <folder>]
param(
    [string]$Out = 'MabiCharSim_Standalone.html',
    [string]$Src = $PSScriptRoot
)
$ErrorActionPreference = 'Stop'
$utf8 = New-Object System.Text.UTF8Encoding $false
$ignoreCase = [Text.RegularExpressions.RegexOptions]'IgnoreCase, CultureInvariant'

function Read-SimFile([string]$rel) {
    $file = Join-Path $Src $rel
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Missing file: $file"
    }
    return [IO.File]::ReadAllText($file, $utf8)
}

function Get-ScriptBlock([string]$text, [string]$id) {
    $text = [regex]::Replace($text, '</(?=script)', '<\/', $ignoreCase)
    return '<script id="' + $id + '">' + "`n" + $text + "`n</script>"
}

$page = Read-SimFile 'index.html'

function Replace-Once([string]$old, [string]$new) {
    $i = $script:page.IndexOf($old, [StringComparison]::Ordinal)
    if ($i -lt 0) { throw "index.html does not contain: $old" }
    $script:page = $script:page.Substring(0, $i) + $new + $script:page.Substring($i + $old.Length)
}

Replace-Once '<link rel="stylesheet" href="app.css">' ('<style id="src-app-css">' + "`n" + (Read-SimFile 'app.css') + "`n</style>")
Replace-Once '<script src="../MabiWiki/packs.js"></script>' (Get-ScriptBlock (Read-SimFile '..\MabiWiki\packs.js') 'src-packs')
Replace-Once '<script src="../MabiWiki/lib/three-bundle.min.js"></script>' (Get-ScriptBlock (Read-SimFile '..\MabiWiki\lib\three-bundle.min.js') 'src-three')
Replace-Once '<script src="sim3d.js"></script>' (Get-ScriptBlock (Read-SimFile 'sim3d.js') 'src-sim3d')
Replace-Once '<script src="app.js"></script>' (Get-ScriptBlock (Read-SimFile 'app.js') 'src-app')

$full = [IO.Path]::GetFullPath($(if ([IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path (Get-Location) $Out }))
$dir = Split-Path $full
if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
[IO.File]::WriteAllText($full, $script:page, $utf8)
Write-Host "Wrote $full ($((Get-Item -LiteralPath $full).Length) bytes)"
