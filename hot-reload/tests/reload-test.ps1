# End-to-end test of reloading, run from an installed bin/ folder (cmake --install):
#   powershell -ExecutionPolicy Bypass -File reload-test.ps1
# Starts fake-game.exe (which loads hot-reload-host.dll and through it sample-mod.dll, bonus 1), then
# checks that replacing the mod file, and the reload/unload/load commands, change what the
# running game computes, that the mod's state survives reloads, and that commands the host
# doesn't know reach the mod's handler only while the mod is loaded.
param([int]$Port = 27050, [int]$Timeout = 15)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

function Send-Command([string]$Line) {
  $client = New-Object Net.Sockets.TcpClient('127.0.0.1', $Port)
  try {
    $stream = $client.GetStream()
    $bytes = [Text.Encoding]::ASCII.GetBytes("$Line`n")
    $stream.Write($bytes, 0, $bytes.Length)
    (New-Object IO.StreamReader($stream)).ReadToEnd().Trim()
  } finally { $client.Close() }
}

# the bonus the hooked game_score currently adds: score - round * 10 on the latest output line
function Get-Bonus {
  $line = Get-Content $out -Tail 1 -ErrorAction SilentlyContinue
  if ($line -match '^round (\d+) score (-?\d+)$') { [int]$Matches[2] - 10 * [int]$Matches[1] }
}

function Wait-Bonus([int]$Bonus, [string]$Step) {
  $deadline = (Get-Date).AddSeconds($Timeout)
  while ((Get-Bonus) -ne $Bonus) {
    if ((Get-Date) -gt $deadline -or $game.HasExited) {
      throw "$Step`: expected bonus $Bonus, game shows $(Get-Bonus)"
    }
    Start-Sleep -Milliseconds 100
  }
  "ok   $Step (bonus $Bonus)"
}

$out = Join-Path $PSScriptRoot 'fake-game.out'
Remove-Item $out, hot-reload-host.log -ErrorAction SilentlyContinue
Copy-Item sample-mod-1.dll sample-mod.dll -Force
$game = Start-Process .\fake-game.exe -PassThru -NoNewWindow -RedirectStandardOutput $out
try {
  Wait-Bonus 1 'mod loaded at start'
  Copy-Item sample-mod-2.dll sample-mod.dll -Force
  Wait-Bonus 2 'file change reloaded the mod'

  $status = Send-Command status | ConvertFrom-Json
  if (-not $status.loaded -or $status.generation -ne 1 -or -not $status.commands) {
    throw "status: $(Send-Command status)"
  }
  "ok   status reports generation 1 and the mod's command handler"

  $reply = Send-Command bonus
  if ($reply -notmatch '^bonus 2, \d+ calls$') { throw "bonus replied: $reply" }
  "ok   a mod command reached the mod ($reply)"
  $reply = Send-Command nonsense
  if ($reply -notmatch "^error: .*the mod doesn't know it either$") { throw "nonsense replied: $reply" }
  "ok   a command neither knows is an error"

  $reply = Send-Command reload
  if ($reply -ne 'ok: generation 2') { throw "reload replied: $reply" }
  Wait-Bonus 2 'reload command'
  [void](Send-Command unload)
  Wait-Bonus 0 'unload removed the hook'
  $reply = Send-Command bonus
  if ($reply -notmatch '^error: .*no mod loaded$') { throw "bonus after unload replied: $reply" }
  "ok   no mod command while unloaded"
  [void](Send-Command load)
  Wait-Bonus 2 'load command'

  $log = Send-Command 'log 200'
  if ($log -notmatch 'generation 3, ([1-9]\d*) calls so far') { throw "state did not survive reloads:`n$log" }
  "ok   state survived reloads ($($Matches[1]) calls counted before generation 3)"
  "PASS"
} catch {
  "FAIL: $_"
  "--- hot-reload-host.log"
  Get-Content hot-reload-host.log -ErrorAction SilentlyContinue
  exit 1
} finally {
  if (-not $game.HasExited) { $game.Kill() }
}
