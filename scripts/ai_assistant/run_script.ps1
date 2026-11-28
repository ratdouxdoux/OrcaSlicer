# Runs one scripted conversation with the print assistant in a slicer window of its own and waits
# for its record, so the assistant can be tested without a person at the keyboard.
#
#   run_script.ps1 -Name <run> -Prompts <prompt[]> [-Models <file[]> | -Project <file>] [-Answers <text[]>]
#       Sends each prompt as a turn to the provider and model saved in the application, with its
#       saved key: every such run is paid for. Answers go to the cards of the first turn, in order:
#       a button's number from 0, or words from its label; the first button when none is given.
#   run_script.ps1 -Name <run> -TurnsFile <turns.json> [-Models ...] [-Trace] [-Gap <ms>]
#       Runs turns written out in full. A turn made of tool calls needs no provider, costs nothing
#       and repeats exactly: record_to_replay.pl makes such turns from a record, and replays\ has two.
#
# The run is written to build\ai_runs\<run>\record.json, and the project it leaves to result.3mf
# beside it; summarize_run.pl prints the record as a timeline. The window is started through
# Explorer so that it has the user's profile, as when they start the application themselves.
# -Scope sets the edit scope, -Apply applies the preview at the end and -Dismiss dismisses it, -NoSave keeps no project,
# -Limit is the time allowed in seconds, -Trace notes every project id, -Gap waits between
# replayed calls, -Exe names another build, and -Screenshots saves pictures of the panel beside the
# record: panel_N.png as the user sees it and panel_open_N.png with every details line opened.
param([string]$Name, [string[]]$Prompts = @(), [string[]]$Models = @(), [string]$Project = '', [string[]]$Answers = @(), [string]$Scope = '',
      [int]$Limit = 1500, [switch]$Apply, [switch]$Dismiss, [switch]$NoSave, [string]$TurnsFile = '', [switch]$Trace, [int]$Gap = 0, [string]$Exe = '', [switch]$Screenshots)

$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $Exe) { $Exe = Join-Path $root 'build\src\Release\snapmaker-orca.exe' }
$dir  = Join-Path (Join-Path $root 'build\ai_runs') $Name
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$record = Join-Path $dir 'record.json'
if (Test-Path $record) { Remove-Item $record -Force -Confirm:$false }

$turns = @()
for ($i = 0; $i -lt $Prompts.Count; $i++) {
    $turn = [ordered]@{ prompt = $Prompts[$i] }
    if ($i -eq 0 -and $Answers.Count -gt 0) {
        $turn.answers = @($Answers | ForEach-Object { if ($_ -match '^\d+$') { [int]$_ } else { $_ } })
    }
    $turns += $turn
}
$script = [ordered]@{ record = $record; turns = @($turns); limit_seconds = $Limit; quit = $true }
if ($Project)          { $script.project = $Project }
elseif ($Models.Count) { $script.models = @($Models) }
if ($Scope)            { $script.scope = $Scope }
if ($Apply)            { $script.apply = $true }
if ($Dismiss)          { $script.dismiss = $true }
if ($Trace)            { $script.trace_ids = $true }
if ($Gap -gt 0)        { $script.call_gap_ms = $Gap }
if ($Screenshots)      { $script.screenshots = (Join-Path $dir 'panel') }
if (-not $NoSave)      { $script.save_project = (Join-Path $dir 'result.3mf') }
$scriptPath = Join-Path $dir 'script.json'
if ($TurnsFile) { $script.turns = '@@TURNS@@' } elseif ($turns.Count -eq 0) { "${Name}: give -Prompts or -TurnsFile"; exit 1 }
$text = $script | ConvertTo-Json -Depth 6
if ($TurnsFile) {
    # Turns written out in full go in as they are: their nesting is deeper than this shell converts reliably.
    $text = $text.Replace('"@@TURNS@@"', [System.IO.File]::ReadAllText($TurnsFile))
}
[System.IO.File]::WriteAllText($scriptPath, $text, (New-Object System.Text.UTF8Encoding($false)))

$cmd = Join-Path $dir 'run.cmd'
[System.IO.File]::WriteAllText($cmd, "@echo off`r`nset `"SNAPMAKER_ORCA_AI_SCRIPT=$scriptPath`"`r`nstart `"`" `"$exe`"`r`n", [System.Text.Encoding]::ASCII)

$before = @(Get-Process snapmaker-orca -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
explorer.exe $cmd
$watch = [Diagnostics.Stopwatch]::StartNew()
$run   = $null
while (-not $run -and $watch.Elapsed.TotalSeconds -lt 60) {
    Start-Sleep -Milliseconds 500
    $run = Get-Process snapmaker-orca -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id } | Select-Object -First 1
}
if (-not $run) { "${Name}: the slicer did not start"; exit 1 }
"${Name}: started pid $($run.Id)"
while (-not (Test-Path $record) -and -not $run.HasExited -and $watch.Elapsed.TotalSeconds -lt ($Limit + 120)) { Start-Sleep -Seconds 2 }
$seconds = [int]$watch.Elapsed.TotalSeconds
if (Test-Path $record) {
    # Give the window time to close by itself.
    if (-not $run.WaitForExit(30000)) { "${Name}: pid $($run.Id) is still open after the record was written" }
    "${Name}: record written after ${seconds}s: $record"
} elseif ($run.HasExited) {
    "${Name}: the slicer exited after ${seconds}s without a record"
} else {
    "${Name}: no record after ${seconds}s; pid $($run.Id) is still running, title [$($run.MainWindowTitle)]"
}
if (-not $run.HasExited) {
    # A dialog the run is waiting behind shows up as a second window of the process.
    Add-Type @'
using System; using System.Text; using System.Collections.Generic; using System.Runtime.InteropServices;
public static class RunWindows {
    delegate bool EnumProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc f, IntPtr l);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassName(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    public static List<string> Of(uint pid) {
        var found = new List<string>();
        EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid && IsWindowVisible(h)) { var t = new StringBuilder(300); var c = new StringBuilder(100); GetWindowText(h, t, 300); GetClassName(h, c, 100); found.Add(c + " | " + t); } return true; }, IntPtr.Zero);
        return found;
    }
}
'@
    [RunWindows]::Of([uint32]$run.Id) | ForEach-Object { "${Name}: open window: $_" }
    Stop-Process -Id $run.Id -Force -Confirm:$false
    "${Name}: stopped the test window"
}
