# Starts an Unreal editor for testing, waits for its window + 30 s, prints the pid.
# usage: powershell -File launch_editor.ps1 -Project C:\path\Game.uproject [-Engine "C:\Program Files\Epic Games\UE_5.8"] [-Exe UnrealEditor-Win64-DebugGame.exe]
param(
    [Parameter(Mandatory = $true)][string]$Project,
    [string]$Engine = "C:\Program Files\Epic Games\UE_5.8",
    [string]$Exe = "UnrealEditor-Win64-DebugGame.exe"
)
$name = [IO.Path]::GetFileNameWithoutExtension($Project)
$p = Start-Process (Join-Path $Engine "Engine\Binaries\Win64\$Exe") -ArgumentList "`"$Project`"" -WorkingDirectory (Split-Path $Project) -PassThru
$deadline = (Get-Date).AddMinutes(8)
do { Start-Sleep 5; $p.Refresh() } until ($p.HasExited -or $p.MainWindowTitle -match $name -or (Get-Date) -gt $deadline)
Start-Sleep 30
$p.Refresh()
"pid=$($p.Id) exited=$($p.HasExited) ws=$([math]::Round($p.WorkingSet64/1GB,2))GB"
