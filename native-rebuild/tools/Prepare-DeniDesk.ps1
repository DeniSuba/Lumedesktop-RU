param(
 [Parameter(Mandatory=$true)][string]$OriginalDirectory,
 [string]$Destination = (Join-Path $env:LOCALAPPDATA 'DeniDesk-Preview'),
 [switch]$ImagesOnly,
 [switch]$CheckOnly
)
$ErrorActionPreference='Stop'
$root=$PSScriptRoot
$original=[IO.Path]::GetFullPath((Resolve-Path -LiteralPath $OriginalDirectory).Path).TrimEnd('\')
$target=[IO.Path]::GetFullPath($Destination).TrimEnd('\')
if ($original.Equals($target,[StringComparison]::OrdinalIgnoreCase) -or
    $target.StartsWith($original+'\',[StringComparison]::OrdinalIgnoreCase) -or
    $original.StartsWith($target+'\',[StringComparison]::OrdinalIgnoreCase)) {throw 'Use a separate DeniDesk directory, not the existing Lume installation.'}
if (Test-Path -LiteralPath $target) {throw 'Destination already exists. Choose a new empty directory; nothing was replaced.'}
$manifestPath=Join-Path $root 'preview-manifest.json'
$manifest=Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
if ($manifest.version -ne 1 -or $manifest.productVersion -notmatch '^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$' -or $manifest.commit -notmatch '^[0-9a-f]{40}$') {throw 'Invalid preview manifest'}
function SafePath([string]$base,[string]$relative) {
 if ($relative -notmatch '^[A-Za-z0-9_][A-Za-z0-9_.@+ /-]*$' -or
     ($relative.Split('/') | Where-Object {$_ -eq '.' -or $_ -eq '..' -or $_ -eq '' -or $_.EndsWith('.') -or $_.EndsWith(' ')})) {throw "Unsafe path: $relative"}
 return Join-Path $base $relative
}
function Matches([string]$path,[string]$sha) {
 if ($sha -notmatch '^[0-9a-fA-F]{64}$' -or !(Test-Path -LiteralPath $path -PathType Leaf)) {return $false}
 $item=Get-Item -LiteralPath $path -Force
 if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {return $false}
 return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -eq $sha
}
$stage=$target+'.preparing-'+[guid]::NewGuid().ToString('N')
try {
 New-Item -ItemType Directory -Path $stage | Out-Null
 foreach ($entry in $manifest.files) {
  if ($entry.kind -notin @('owned','local','ui','ui-owned','player')) {throw 'Invalid entry kind'}
  $relative=[string]$entry.path
  if ($ImagesOnly -and $entry.kind -eq 'player') {continue}
  $dest=SafePath $stage $relative
  $inputFile=if ($entry.kind -in @('owned','ui-owned')) {SafePath (Join-Path $root 'payload') $relative} else {SafePath $original $relative}
  if (!(Matches $inputFile $entry.sha256) -and $entry.kind -eq 'ui') {
   $recovery=SafePath $original ($relative -replace '^ui/','ui-recovery/')
   if (Matches $recovery $entry.sha256) {$inputFile=$recovery}
   elseif ($relative -match '\.(js|mjs|css|html|json|txt|md)$') {
    # Fetch only source text from the exact published source commit, never media.
    $path=($relative.Split('/')|ForEach-Object {[Uri]::EscapeDataString($_)}) -join '/'
    $url='https://raw.githubusercontent.com/DeniSuba/Lumedesktop-RU/'+$manifest.commit+'/native-rebuild/'+$path
    New-Item -ItemType Directory -Force -Path (Split-Path $dest -Parent)|Out-Null
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $dest -TimeoutSec 30 -MaximumRedirection 0
    if (!(Matches $dest $entry.sha256)) {throw "Source hash mismatch: $relative"}
    $inputFile=$dest
   }
  }
  if (!(Matches $inputFile $entry.sha256)) {throw "Missing or different local dependency: $relative. Keep your original app unchanged."}
  if ($inputFile -ne $dest) {
   New-Item -ItemType Directory -Force -Path (Split-Path $dest -Parent)|Out-Null
   Copy-Item -LiteralPath $inputFile -Destination $dest
  }
  if (!(Matches $dest $entry.sha256)) {throw "Copied file hash mismatch: $relative"}
  if ($entry.kind -in @('ui','ui-owned')) {
   $backup=SafePath $stage ($relative -replace '^ui/','ui-recovery/')
   New-Item -ItemType Directory -Force -Path (Split-Path $backup -Parent)|Out-Null
   Copy-Item -LiteralPath $dest -Destination $backup
   if (!(Matches $backup $entry.sha256)) {throw "Recovery copy mismatch: $relative"}
  }
 }
 $marker=Join-Path $stage 'denidesk-install.json'
 Copy-Item -LiteralPath $manifestPath -Destination $marker
 if ((Get-FileHash -LiteralPath $marker).Hash -ne (Get-FileHash -LiteralPath $manifestPath).Hash) {throw 'Installation marker hash mismatch'}
 if ($CheckOnly) {Write-Host 'CHECK OK: all requested files and recovery hashes match; nothing installed.'}
 else {
  [IO.Directory]::Move($stage,$target)
  Write-Host "DeniDesk prepared: $target"
  Write-Host 'Close Lume in its tray before starting the separate LumeShell.exe. No autostart, no automatic launch.'
 }
} finally {
 if(Test-Path -LiteralPath $stage) {Remove-Item -LiteralPath $stage -Recurse -Force}
}
