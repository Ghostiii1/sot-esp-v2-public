# Polls for PING4 signals after F9. Writes result file and returns.
# Timeout: 90 seconds. Any one signal = SUCCESS.
param(
    [string]$ResultFile = "$PSScriptRoot\PING4_RESULT.txt",
    [int]$TimeoutSec    = 90
)

$ErrorActionPreference = 'SilentlyContinue'
$deadline = (Get-Date).AddSeconds($TimeoutSec)
$found    = $false
$channel  = $null
$detail   = $null

Write-Host "Watching for PING4 signals (max $TimeoutSec s)..."
Write-Host "Drueck F9 im SoT-Fenster!"
Write-Host ""

while ((Get-Date) -lt $deadline -and -not $found) {
    # ch: named event
    try {
        $ev = [System.Threading.EventWaitHandle]::OpenExisting("Global\PING4_FIRED")
        if ($ev.WaitOne(0)) {
            $found = $true; $channel = "named_event"
            $detail = "Global\PING4_FIRED signaled"
        }
        $ev.Dispose()
    } catch {}

    if (-not $found) {
        # ch: shared memory
        try {
            $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting("Global\PING4_SHMEM")
            $acc = $mmf.CreateViewAccessor(0, 64)
            $bytes = New-Object byte[] 14
            $acc.ReadArray(0, $bytes, 0, 14)
            $str = [System.Text.Encoding]::ASCII.GetString($bytes).TrimEnd([char]0)
            if ($str -like "PING4_ALIVE*") {
                $found = $true; $channel = "shmem"
                $detail = "Global\PING4_SHMEM='$str'"
            }
            $acc.Dispose(); $mmf.Dispose()
        } catch {}
    }

    if (-not $found) {
        # ch: file write
        if (Test-Path "C:\Users\Public\Dumper-7\PING4.txt") {
            $sz = (Get-Item "C:\Users\Public\Dumper-7\PING4.txt").Length
            if ($sz -gt 0) {
                $found = $true; $channel = "file"
                $detail = "C:\Users\Public\Dumper-7\PING4.txt size=$sz"
            }
        }
    }

    if (-not $found) { Start-Sleep -Milliseconds 500 }
}

$timestamp = Get-Date -Format "yyyy-MM-dd HH:mm:ss"

if ($found) {
    $out = @"
SoT ESP - PING4 RESULT @ $timestamp

RESULT: SUCCESS
CHANNEL: $channel
DETAIL:  $detail

=> DllMain/PingThread fired. Vector works.
=> Next step: build real injectable payload (not ping) or use external walker.

The injection channel is proven. Ollie can now ship a real ESP data payload.
"@
} else {
    # diagnostic
    $sotpid     = (Get-Process SoTGame -EA SilentlyContinue).Id
    $ovpid      = (Get-Process SeaOverlay -EA SilentlyContinue).Id
    $eacpid     = (Get-Process EasyAntiCheat_EOS -EA SilentlyContinue).Id
    $pingfile   = Test-Path "C:\Users\Public\Dumper-7\PING4.txt"

    $out = @"
SoT ESP - PING4 RESULT @ $timestamp

RESULT: TIMEOUT ($TimeoutSec s elapsed, no signal)

Diagnose:
  SoTGame.exe PID:         $sotpid
  SeaOverlay.exe PID:      $ovpid
  EasyAntiCheat_EOS PID:   $eacpid
  PING4.txt existiert:     $pingfile

Alle 3 PING4-Kanaele silent:
  - Global\PING4_FIRED      event: not signaled
  - Global\PING4_SHMEM      shmem: not present / wrong magic
  - PING4.txt               file:  not written

=> DllMain/PingThread wurde NICHT gerufen in SoTGame.
=> Pruefen:
   1. Driver Log HUD (F10): zeile 'sotdrv: mmap: ZwCreateThreadEx status=0xXXXXXXXX spawned=?'
      - status=0x0 spawned=1 -> thread created, EAC injectet payload runtime
      - status=0xC0000022   -> EAC ObRegisterCallbacks blockt handle
      - status=0xC0000005   -> driver bug
      - status=0xC000003B   -> invalid start address
   2. Hast du F9 im SoT-Fenster gedrueckt (nicht in overlay, nicht im background)?

Wenn status=0x0 UND spawned=1 UND trotzdem silent:
   -> EAC gated nicht nur APC sondern auch neue threads in SoTGame
   -> Naechster Schritt: full thread-hijack (PsSuspendThread + context patch)
     ODER (empfohlen): externer UE-reflection-walker ohne injection
"@
}

$out | Out-File -FilePath $ResultFile -Encoding UTF8 -Force
Write-Host ""
Write-Host "Result written to $ResultFile"
Write-Host ""
Write-Host $out
