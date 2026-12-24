param([Parameter(Mandatory=$true)][string]$Output)
$ErrorActionPreference='Stop'
$repo=(Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$release=Join-Path $repo 'build-artifacts/native-rebuild/release'
$commit=(& git -C $repo rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0 -or $commit -notmatch '^[0-9a-f]{40}$') {throw 'No source commit'}
$header=Get-Content -LiteralPath (Join-Path $repo 'native-rebuild/core/application_settings/application_settings.h') -Raw
if ($header -match 'DeniDeskVersion\[\] = "([0-9]+\.[0-9]+\.[0-9]+)"') {$productVersion=$Matches[1]} else {throw 'Missing DeniDesk product version'}
$uiVersion=Get-Content -LiteralPath (Join-Path $repo 'native-rebuild/ui/application-settings.js') -Raw -Encoding UTF8
if (!$uiVersion.Contains("$productVersion · Preview")) {throw 'DeniDesk UI version differs from update version'}

if (Test-Path -LiteralPath $Output) {throw 'Preview output already exists'}
New-Item -ItemType Directory -Path $Output | Out-Null
$rows=[Collections.Generic.List[object]]::new()
function AddFile([string]$relative,[string]$kind,[string]$from) {
 if (!(Test-Path -LiteralPath $from -PathType Leaf)) {throw "Missing build file: $relative"}
 $hash=(Get-FileHash -LiteralPath $from -Algorithm SHA256).Hash.ToLowerInvariant()
 $rows.Add([ordered]@{path=$relative;kind=$kind;sha256=$hash})
 if($kind -in @('owned','ui-owned')) {
  $dest=Join-Path (Join-Path $Output 'payload') $relative
  New-Item -ItemType Directory -Force -Path (Split-Path $dest -Parent)|Out-Null
  Copy-Item -LiteralPath $from -Destination $dest
 }
}
# Source-built, own products only. Original media and third party binary assets are not uploaded.
foreach($name in @('DeniDeskUpdater.exe','LumeShell.exe','LumeLauncher.exe','LumeIconHost.exe','LumeGlass.dll','LumeGlass.NOTICE','LumeMinimizeHost32.exe','LumeMinimizeHost64.exe','LumeMinimizeHook32.dll','LumeMinimizeHook64.dll','LumeMinimize.NOTICE.md','LumeMinimize.SOURCES.md')) {
 AddFile $name 'owned' (Join-Path $release $name)
}
AddFile 'wallpaper-runtime/lume-mpv-stream.dll' 'owned' (Join-Path $release 'lume-mpv-stream.dll')
AddFile 'LICENSE' 'owned' (Join-Path $repo 'LICENSE')
AddFile 'THIRD-PARTY.md' 'owned' (Join-Path $repo 'THIRD-PARTY.md')
AddFile 'miniz-LICENSE.txt' 'owned' (Join-Path $repo 'native-rebuild/vendor/miniz/LICENSE')
AddFile 'miniz-SOURCES.md' 'owned' (Join-Path $repo 'native-rebuild/vendor/miniz/SOURCES.md')
AddFile 'README.DeniDesk.md' 'owned' (Join-Path $repo 'README.DeniDesk.md')
foreach($name in @('WebView2Loader.dll','WebView2-LICENSE.txt','WebView2-NOTICE.txt')) {
 AddFile $name 'local' (Join-Path $release $name)
}
$taskbar=Join-Path $release 'taskbar-runtime'
Get-ChildItem -LiteralPath $taskbar -File -Recurse | ForEach-Object {
 $rel=$_.FullName.Substring($taskbar.Length+1).Replace('\','/')
 AddFile ('taskbar-runtime/'+$rel) 'local' $_.FullName
}
$ui=Join-Path $release 'ui'
# Only the reviewed, modified AGPL application source text is shipped with
# this preview. Exact unchanged original assets still come from the local install.
$modifiedUi=@('account.js','app.css','app.js','application-settings.js','bridge.js','clock.js',
 'compact-widget-thumbnails.js','component-settings-commands.js','countdown.js',
 'diagnostics.js','index.html','island-styles.js','localization.js','lume-modal.js',
 'minimize.js','moments.js','notes.js','pages.js','pomodoro.js','russian.js',
 'settings-account-protocol.js','settings-frame.css','settings-frame.js','state.js','titlebar.js',
 'todo-board.js','todo-common.js','todo-sheet.js','wallpapers.js')
foreach($relative in (Get-Content -LiteralPath (Join-Path $ui 'payload-manifest.txt'))) {
 if(!$relative){continue}
 $source=Join-Path $ui $relative
 $kind=if ($relative -cin $modifiedUi) {'ui-owned'} else {'ui'}
 AddFile ('ui/'+$relative) $kind $source
}
$rows.Add([ordered]@{path='wallpaper-runtime/mpv.exe';kind='player';sha256='3BA74E88277E76E830967BEA421E63492A43603F6950858B1217CC57C2D1A4E5'.ToLowerInvariant()})
$rows.Add([ordered]@{path='wallpaper-runtime/d3dcompiler_43.dll';kind='player';sha256='4B074A3976399DC735484F5D43D04B519B7BDEE8AC719D9AB8ED6BD4E6BE0345'.ToLowerInvariant()})
[ordered]@{version=1;productVersion=$productVersion;commit=$commit;files=$rows.ToArray()} | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $Output 'preview-manifest.json') -Encoding UTF8
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Prepare-DeniDesk.ps1') -Destination $Output
