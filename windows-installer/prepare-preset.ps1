<#
.SYNOPSIS
    Writes the router preset the launcher starts with: a copy of models.ini
    without the models whose GGUF file is missing.

.DESCRIPTION
    Windows counterpart of the same step in docker-dual/entrypoint.sh.  The
    installer ships no model weights, so the sections of models.ini that name
    a local file (`model = ...`) exist only once that file is there.  The
    router would list such a model and fail every load of it, so it is left
    out here and named on the console.  Sections that fetch their own model
    (hf-repo, model-url, docker-repo) and the models added from the admin
    panel are not affected.

    Values are cut like the preset parser does: at the first ';' or '#', then
    trimmed.  A relative path is resolved from the current directory, as the
    server does (the launcher runs both from the same folder).

    Exit code 0: -Out was written and is the preset to use.  Anything else:
    use -In as it is.
#>
param(
    [Parameter(Mandatory = $true)] [string] $In,
    [Parameter(Mandatory = $true)] [string] $Out
)

$ErrorActionPreference = "Stop"

$lines = [System.IO.File]::ReadAllLines($In)

$header    = '^[ \t]*\[([^\]]*)\][ \t]*([;#].*)?$'
$modelKey  = '^[ \t]*(model|m|LLAMA_ARG_MODEL)[ \t]*='
$remoteKey = '^[ \t]*(hf-repo|hf|hfr|LLAMA_ARG_HF_REPO|model-url|mu|LLAMA_ARG_MODEL_URL|docker-repo|dr|LLAMA_ARG_DOCKER_REPO)[ \t]*='

function Get-IniValue([string] $line) {
    $v = $line.Substring($line.IndexOf('=') + 1)
    $cut = $v.IndexOfAny([char[]] ';#')
    if ($cut -ge 0) { $v = $v.Substring(0, $cut) }
    return $v.Trim()
}

# section names are case-sensitive, like the preset parser
$order  = New-Object 'System.Collections.Generic.List[string]'
$path   = New-Object 'System.Collections.Generic.Dictionary[string,string]'
$remote = New-Object 'System.Collections.Generic.Dictionary[string,bool]'
$sec = ''
foreach ($line in $lines) {
    if ($line -match $header) {
        $sec = $Matches[1].Trim()
        if (-not $path.ContainsKey($sec)) { $order.Add($sec) }
        # a repeated header starts the section over, like the preset parser
        $path[$sec] = ''
        $remote[$sec] = $false
        continue
    }
    if ($sec -eq '' -or $sec -eq '*') { continue }
    if ($line -cmatch $modelKey) {
        $path[$sec] = Get-IniValue $line
    } elseif ($line -cmatch $remoteKey) {
        if ((Get-IniValue $line) -ne '') { $remote[$sec] = $true }
    }
}

$drop = New-Object 'System.Collections.Generic.HashSet[string]'
foreach ($s in $order) {
    $p = $path[$s]
    if ($p -ne '' -and -not $remote[$s] -and -not (Test-Path -LiteralPath $p)) {
        [void] $drop.Add($s)
        Write-Host "[launcher] model `"$s`" is not offered: $p not found. Add a model in the admin panel, drop a .gguf into the models folder, or fix the path in models.ini."
    }
}

$kept = New-Object 'System.Collections.Generic.List[string]'
$skip = $false
foreach ($line in $lines) {
    if ($line -match $header) { $skip = $drop.Contains($Matches[1].Trim()) }
    if (-not $skip) { $kept.Add($line) }
}
# UTF-8 without a BOM
[System.IO.File]::WriteAllLines($Out, $kept)
exit 0
