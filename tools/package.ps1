[CmdletBinding()]
param(
    [string]$BuildDirectory = '.build/windows-vs2022',
    [string]$ToolsDirectory = '.temp/dependencies/tools',
    [string]$Repository = $env:GITHUB_REPOSITORY,
    [string]$Tag
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $Repository) { throw 'Specify -Repository OWNER/REPOSITORY for the download URLs' }
if ($Repository -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') { throw 'Invalid repository name' }
Push-Location $root
try {
    $manifest = Get-Content plugins/GatherEgg/manifest.json -Raw | ConvertFrom-Json
    $version = $manifest.version
    if (-not $Tag) { $Tag = "v$version" }
    if ($Tag -cne "v$version") { throw "Tag $Tag must match manifest version v$version" }
    $catalog = Get-Content pluginmaster.json -Raw | ConvertFrom-Json -AsHashtable -NoEnumerate
    if ($catalog -isnot [Array] -or $catalog.Count -ne 1 -or
        $catalog[0] -isnot [Collections.IDictionary]) {
        throw 'pluginmaster.json must be an array containing the single plugin'
    }
    $entry = $catalog[0]

    cmake --install $BuildDirectory --config RelWithDebInfo --prefix .temp/stage --component GameRuntime
    if ($LASTEXITCODE -ne 0) { throw 'Plugin installation failed' }
    $package = Join-Path $root '.temp/stage/Cabbird/plugins/GatherEgg'
    & (Join-Path $ToolsDirectory 'cabbird-plugin.exe') validate $package
    if ($LASTEXITCODE -ne 0) { throw 'Plugin package validation failed' }

    $output = Join-Path $root 'dist'
    New-Item -ItemType Directory -Force -Path $output | Out-Null
    $archiveName = "$($manifest.id)-$version.zip"
    $archive = Join-Path $output $archiveName
    if (Test-Path -LiteralPath $archive) { Remove-Item -LiteralPath $archive }
    [IO.Compression.ZipFile]::CreateFromDirectory($package, $archive)
    $download = "https://github.com/$Repository/releases/download/$Tag/$archiveName"
    $entry.Name = $manifest.name
    $entry.InternalName = $manifest.id
    $entry.Version = $version
    $entry.Author = $manifest.author
    $entry.Description = $manifest.description
    $entry.Games = @($manifest.games)
    $entry.ApiMajor = $manifest.api.major
    $entry.RepoUrl = "https://github.com/$Repository"
    $entry.DownloadLinkInstall = $download
    $entry.DownloadLinkUpdate = $download
    ConvertTo-Json -InputObject @($entry) -Depth 8 |
        Set-Content -LiteralPath (Join-Path $output 'pluginmaster.json') -Encoding utf8NoBOM
    Write-Host "Packaged $archive"
} finally {
    Pop-Location
}
