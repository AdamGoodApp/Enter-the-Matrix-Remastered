# LOCAL (ETM) capture pass: runs the game windowed + muted with texture dumping on so every texture is written to
# <exe dir>\textures\dumps. Build agent runs this (not other agents). XBE_PAD_SCRIPT drives menus/levels; see
# research\texture_coverage.md. Dumps stay local, never commit or release them.
param([string]$Exe = "$PSScriptRoot\..\game\out\build\release\EnterTheMatrix.exe",
      [string]$PadScript = "", [int]$Seconds = 300)
$env:ETM_TEXTURE_DUMP = "1"; $env:ETM_TEXTURE_REPLACE = "0"; $env:ETM_NO_LAUNCHER = "1"; $env:XBE_MUTE = "1"
if ($PadScript) { $env:XBE_PAD_SCRIPT = $PadScript }
if (Get-Process EnterTheMatrix -ErrorAction SilentlyContinue) { throw "game already running (user may be playing)" }
$p = Start-Process $Exe -WorkingDirectory (Split-Path $Exe) -PassThru
Start-Sleep $Seconds
if (!$p.HasExited) { Stop-Process -Id $p.Id }
Get-ChildItem (Join-Path (Split-Path $Exe) "textures\dumps") -Filter *.png | Measure-Object | ForEach-Object { "dumped: $($_.Count) PNGs" }
