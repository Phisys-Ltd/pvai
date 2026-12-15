# What the pvai MSI (packaging/windows/pvai.wxs) does around its files, per mode. The
# build (scripts/windows-msi.sh) carries this script in the MSI as one
# powershell -EncodedCommand per mode, with the line `$Mode = '...'` put in front, and
# WixQuietExec runs it hidden, as the installing user. Its output goes into the
# installer's log. It never fails the installation: it always exits 0.
#
#   before     install, upgrade, repair, before InstallValidate: stops the daemon and
#              moves the running programs aside (below)
#   uninstall  plain uninstall, before InstallValidate: the same, after it removed the
#              logon task (pvai uninstall-service)
#   rollback   a failed installation: puts the programs that were moved aside back
#              where they are missing
#
# The daemon: `pvai daemon stop` refuses while prompts wait in a queue. It is asked
# again every 5 s for 60 s, then stopped with --force, which drops them. No daemon
# running is fine.
#
# The programs in use: every `pvai run` session runs pvai.exe, and those go on
# running across an upgrade. Windows cannot replace or delete a running program, but
# it can rename it, so pvai.exe and pvaiw.exe become pvai.exe.msi-<ticks>.old before
# the installer copies the new ones. The running sessions keep their old program
# until they are restarted. Such files from an earlier run are deleted first, where
# nothing runs them any more; the ones still running stay until the next time.
# Other *.old files (an earlier manual install's backups) are left alone.
#
# User state (%APPDATA%\pvai: token, pairing keys, restore.json; the inbox) is never
# touched here.

$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'
$dir = Join-Path $env:LOCALAPPDATA 'Programs\pvai'
$programs = 'pvai.exe', 'pvaiw.exe'
"pvai MSI action '$Mode' in $dir"

function Stop-PvaiDaemon {
    $pvai = Join-Path $dir 'pvai.exe'
    if (-not (Test-Path -LiteralPath $pvai)) { 'no pvai.exe yet: no daemon to stop'; return }
    $deadline = (Get-Date).AddSeconds(60)
    while ($true) {
        & $pvai daemon stop 2>&1 | ForEach-Object { "  $_" }
        if ($LASTEXITCODE -eq 0) { return }
        if ((Get-Date) -ge $deadline) { break }
        Start-Sleep -Seconds 5
    }
    'the daemon did not stop within 60 s: stopping it with --force'
    & $pvai daemon stop --force 2>&1 | ForEach-Object { "  $_" }
}

function Move-PvaiPrograms {
    if (-not (Test-Path -LiteralPath $dir)) { return }
    foreach ($old in Get-ChildItem -LiteralPath $dir -File -Filter '*.msi-*.old' -ErrorAction SilentlyContinue) {
        try { Remove-Item -LiteralPath $old.FullName -Force -ErrorAction Stop; "deleted $($old.Name)" }
        catch { "kept $($old.Name) (still running)" }
    }
    $ticks = (Get-Date).Ticks
    foreach ($name in $programs) {
        $path = Join-Path $dir $name
        if (-not (Test-Path -LiteralPath $path)) { continue }
        try { Rename-Item -LiteralPath $path -NewName "$name.msi-$ticks.old" -ErrorAction Stop; "moved $name aside" }
        catch { "could not move $name aside: $($_.Exception.Message)" }
    }
}

function Restore-PvaiPrograms {
    foreach ($name in $programs) {
        $path = Join-Path $dir $name
        if (Test-Path -LiteralPath $path) { continue }
        $newest = Get-ChildItem -LiteralPath $dir -File -Filter "$name.msi-*.old" -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending | Select-Object -First 1
        if ($newest) {
            try { Rename-Item -LiteralPath $newest.FullName -NewName $name -ErrorAction Stop; "restored $name" }
            catch { "could not restore $name`: $($_.Exception.Message)" }
        }
    }
}

try {
    switch ($Mode) {
        'before' { Stop-PvaiDaemon; Move-PvaiPrograms }
        'uninstall' {
            $pvai = Join-Path $dir 'pvai.exe'
            if (Test-Path -LiteralPath $pvai) { & $pvai uninstall-service 2>&1 | ForEach-Object { "  $_" } }
            Stop-PvaiDaemon
            Move-PvaiPrograms
        }
        'rollback' { Restore-PvaiPrograms }
        default { "unknown mode '$Mode'" }
    }
} catch {
    "pvai MSI action '$Mode' failed: $($_.Exception.Message)"
}
exit 0
