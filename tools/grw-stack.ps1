<#
.SYNOPSIS
  Switches the Ghost Recon Wildlands folder between two mutually exclusive mod stacks.

.DESCRIPTION
  The game folder can host exactly one of these at a time, because both want to own dxgi.dll:

    analyzer    the Luma Graphics Analyzer - the tool that produced the recon trace this port was
                built from. Use it to capture a new trace or dump shaders.
    dlss        this project - our minimal-GUI ReShade 6.8.0 fork + Wildlands-DLSS.addon64

  Nothing is ever deleted. Files are MOVED between the game folder and a per-profile stash under
  <game>\_stacks\<profile>\, and 'init' additionally takes a full read-only backup with a byte-size
  and SHA-256 manifest. Restoring is always "switch back", and if the script itself is the problem
  the stash is a plain folder you can copy out of by hand.

  Adapted from tools\acod-stack.ps1 in the AC Odyssey DLSS project, itself adapted from the AC
  Origins one, where the same arrangement rescued the install twice. The machinery is unchanged;
  only the game folder, the process name and the add-on file name differ.

.EXAMPLE
  .\grw-stack.ps1 status
  .\grw-stack.ps1 init
  .\grw-stack.ps1 switch dlss
  .\grw-stack.ps1 switch analyzer
  .\grw-stack.ps1 verify
#>

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet('status', 'init', 'switch', 'verify')]
    [string] $Action,

    [Parameter(Position = 1)]
    [ValidateSet('analyzer', 'dlss')]
    [string] $Stack,

    [string] $GameDir = "D:\Games\Tom Clancy's Ghost Recon Wildlands",

    # Skip the "is the game running" guard. Only for when the check itself misfires.
    [switch] $Force
)

$ErrorActionPreference = 'Stop'

$StacksDir   = Join-Path $GameDir '_stacks'
$BackupDir   = Join-Path $StacksDir 'backup'
$ActiveFile  = Join-Path $StacksDir 'ACTIVE'

# Files owned by each profile. Anything not listed here is a shared game file and is never touched.
# Entries that do not exist are skipped silently - the sets are deliberately a superset so that a
# partially-installed stack still switches cleanly.
$ProfileItems = @{
    'analyzer' = @(
        'dxgi.dll'                          # the Luma Graphics Analyzer single-DLL build
        'ReShade.ini'
    )
    'dlss' = @(
        'dxgi.dll'                          # our minimal-GUI ReShade 6.8.0 fork
        'Wildlands-DLSS.addon64'
        'Wildlands-DLSS.ini'
        'ReShade.ini'
        'ReShadePreset.ini'                 # listed in the install instructions, so it belongs here
    )
}

# Present under both profiles, or belonging to neither, so never moved.
$SharedItems = @(
    'nvngx_dlss.dll'
)

function Write-Head([string] $text) {
    Write-Host ''
    Write-Host $text -ForegroundColor Cyan
    Write-Host ('-' * $text.Length) -ForegroundColor DarkGray
}

function Get-ActiveProfile {
    if (Test-Path -LiteralPath $ActiveFile) { return (Get-Content -LiteralPath $ActiveFile -Raw).Trim() }
    return $null
}

function Set-ActiveProfile([string] $name) {
    Set-Content -LiteralPath $ActiveFile -Value $name -Encoding utf8
}

function Assert-GameNotRunning {
    if ($Force) { return }
    $running = Get-Process -Name 'GRW' -ErrorAction SilentlyContinue
    if ($null -ne $running) {
        throw "GRW.exe is running. Close the game first (or pass -Force if this check is wrong)."
    }
}

function Assert-GameDir {
    if (-not (Test-Path -LiteralPath (Join-Path $GameDir 'GRW.exe'))) {
        throw "No GRW.exe in '$GameDir'. Pass -GameDir with the right path."
    }
}

function Get-ItemFingerprint([string] $path) {
    $item = Get-Item -LiteralPath $path -Force
    if ($item.PSIsContainer) {
        $files = Get-ChildItem -LiteralPath $path -Recurse -File -Force
        $bytes = ($files | Measure-Object -Property Length -Sum).Sum
        return [pscustomobject]@{
            Name   = $item.Name
            Kind   = 'dir'
            Length = [int64]$bytes
            Count  = $files.Count
            Sha256 = ''
            Modified = $item.LastWriteTime
        }
    }
    return [pscustomobject]@{
        Name   = $item.Name
        Kind   = 'file'
        Length = $item.Length
        Count  = 1
        Sha256 = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        Modified = $item.LastWriteTime
    }
}

# Moves one item into or out of a stash. Never overwrites without first moving the occupant aside.
function Move-Item-Safely([string] $from, [string] $to) {
    if (-not (Test-Path -LiteralPath $from)) { return $false }

    $toParent = Split-Path -Parent $to
    if (-not (Test-Path -LiteralPath $toParent)) {
        New-Item -ItemType Directory -Path $toParent -Force | Out-Null
    }

    if (Test-Path -LiteralPath $to) {
        $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
        $displaced = "$to.displaced-$stamp"
        Write-Host "    ! destination existed, kept as $(Split-Path -Leaf $displaced)" -ForegroundColor Yellow
        Move-Item -LiteralPath $to -Destination $displaced -Force
    }

    Move-Item -LiteralPath $from -Destination $to -Force
    return $true
}

function Invoke-Init([string] $Current = 'analyzer') {
    Assert-GameDir
    Assert-GameNotRunning

    if (Test-Path -LiteralPath $ActiveFile) {
        Write-Host "Already initialised (active profile: $(Get-ActiveProfile)). Nothing to do." -ForegroundColor Yellow
        Write-Host "Delete '$ActiveFile' to re-run init." -ForegroundColor DarkGray
        return
    }

    New-Item -ItemType Directory -Path $StacksDir -Force | Out-Null
    New-Item -ItemType Directory -Path $BackupDir -Force | Out-Null
    foreach ($name in $ProfileItems.Keys) {
        New-Item -ItemType Directory -Path (Join-Path $StacksDir $name) -Force | Out-Null
    }

    Write-Head "Backing up the current loose-file set (copy, not move)"

    $manifest = New-Object System.Collections.Generic.List[object]
    $everything = @($ProfileItems['analyzer']) + @($ProfileItems['dlss']) + $SharedItems | Select-Object -Unique

    foreach ($name in $everything) {
        $source = Join-Path $GameDir $name
        if (-not (Test-Path -LiteralPath $source)) { continue }

        $fingerprint = Get-ItemFingerprint $source
        $manifest.Add($fingerprint)
        Copy-Item -LiteralPath $source -Destination (Join-Path $BackupDir $name) -Recurse -Force
        Write-Host ("    {0,-42} {1,12:N0} bytes" -f $fingerprint.Name, $fingerprint.Length)
    }

    $manifest | Export-Csv -LiteralPath (Join-Path $BackupDir 'manifest.csv') -NoTypeInformation -Encoding utf8
    Set-ActiveProfile $Current

    Write-Host ''
    Write-Host "Backup written to $BackupDir" -ForegroundColor Green
    Write-Host "Active profile recorded as '$Current'." -ForegroundColor Green
}

function Invoke-Switch([string] $target) {
    Assert-GameDir
    Assert-GameNotRunning

    if (-not (Test-Path -LiteralPath $ActiveFile)) {
        throw "Not initialised. Run '.\grw-stack.ps1 init' first - it takes the backup this depends on."
    }

    $current = Get-ActiveProfile
    if ($current -eq $target) {
        Write-Host "Profile '$target' is already active. Nothing to do." -ForegroundColor Yellow
        return
    }

    $targetStash = Join-Path $StacksDir $target
    $sourceStash = Join-Path $StacksDir $current

    # Refuse to half-switch. If the target stash has no dxgi.dll the game will launch with no mod
    # layer at all, which looks exactly like "the add-on is broken".
    $targetDxgi = Join-Path $targetStash 'dxgi.dll'
    if (-not (Test-Path -LiteralPath $targetDxgi)) {
        throw @"
'$target' stash has no dxgi.dll - refusing to switch.
Put the right dxgi.dll in: $targetStash
  analyzer   -> the Luma Graphics Analyzer single-DLL build
  dlss       -> our minimal-GUI ReShade 6.8.0 fork
"@
    }

    Write-Head "Stashing '$current'"
    foreach ($name in $ProfileItems[$current]) {
        if (Move-Item-Safely (Join-Path $GameDir $name) (Join-Path $sourceStash $name)) {
            Write-Host "    out  $name"
        }
    }

    Write-Head "Installing '$target'"
    foreach ($name in $ProfileItems[$target]) {
        if (Move-Item-Safely (Join-Path $targetStash $name) (Join-Path $GameDir $name)) {
            Write-Host "    in   $name"
        }
        else {
            Write-Host "    --   $name (not in stash)" -ForegroundColor DarkGray
        }
    }

    Set-ActiveProfile $target

    Write-Host ''
    Write-Host "Active profile is now '$target'." -ForegroundColor Green
    Write-Host "To undo:  .\grw-stack.ps1 switch $current" -ForegroundColor Green
    Invoke-Status
}

function Invoke-Status {
    Assert-GameDir

    $active = Get-ActiveProfile
    Write-Head "Game folder: $GameDir"
    Write-Host ("Active profile: {0}" -f $(if ($active) { $active } else { '<not initialised>' }))

    Write-Head "Present in the game folder"
    $everything = @($ProfileItems['analyzer']) + @($ProfileItems['dlss']) + $SharedItems | Select-Object -Unique
    foreach ($name in ($everything | Sort-Object)) {
        $path = Join-Path $GameDir $name
        if (-not (Test-Path -LiteralPath $path)) { continue }

        $owners = @()
        foreach ($p in $ProfileItems.Keys) { if ($ProfileItems[$p] -contains $name) { $owners += $p } }
        if ($SharedItems -contains $name) { $owners += 'shared' }

        $fingerprint = Get-ItemFingerprint $path
        Write-Host ("    {0,-42} {1,12:N0}  [{2}]" -f $name, $fingerprint.Length, ($owners -join ','))
    }

    foreach ($p in ($ProfileItems.Keys | Sort-Object)) {
        $stash = Join-Path $StacksDir $p
        if (-not (Test-Path -LiteralPath $stash)) { continue }
        $items = Get-ChildItem -LiteralPath $stash -Force
        Write-Head "Stashed under '$p' ($($items.Count) items)"
        foreach ($i in $items) { Write-Host ("    {0}" -f $i.Name) }
    }
}

function Invoke-Verify {
    Assert-GameDir

    $manifestPath = Join-Path $BackupDir 'manifest.csv'
    if (-not (Test-Path -LiteralPath $manifestPath)) {
        throw "No manifest at $manifestPath. Run 'init' first."
    }

    Write-Head "Comparing the game folder against the init-time backup manifest"
    $manifest = Import-Csv -LiteralPath $manifestPath
    $changed = 0

    foreach ($row in $manifest) {
        $path = Join-Path $GameDir $row.Name
        if (-not (Test-Path -LiteralPath $path)) {
            Write-Host ("    ABSENT   {0}" -f $row.Name) -ForegroundColor DarkGray
            continue
        }

        $now = Get-ItemFingerprint $path
        if ($now.Length -ne [int64]$row.Length) {
            Write-Host ("    SIZE     {0}  {1:N0} -> {2:N0}" -f $row.Name, [int64]$row.Length, $now.Length) -ForegroundColor Yellow
            $changed++
        }
        elseif ($row.Sha256 -and $now.Sha256 -and $now.Sha256 -ne $row.Sha256) {
            Write-Host ("    CONTENT  {0}  (same size, different hash)" -f $row.Name) -ForegroundColor Yellow
            $changed++
        }
        else {
            Write-Host ("    ok       {0}" -f $row.Name) -ForegroundColor DarkGray
        }
    }

    Write-Host ''
    if ($changed -eq 0) {
        Write-Host "Everything present matches the backup." -ForegroundColor Green
    }
    else {
        Write-Host "$changed item(s) differ from the backup. That is expected for files this project deploys." -ForegroundColor Yellow
    }
    Write-Host "Read-only backup: $BackupDir" -ForegroundColor DarkGray
}

switch ($Action) {
    'status' { Invoke-Status }
    'init'   { if ($Stack) { Invoke-Init $Stack } else { Invoke-Init } }
    'verify' { Invoke-Verify }
    'switch' {
        if (-not $Stack) { throw "'switch' needs a profile: analyzer | dlss" }
        Invoke-Switch $Stack
    }
}
