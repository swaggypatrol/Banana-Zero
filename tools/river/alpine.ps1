# Fetch only the optional CC0 materials. See README.md for sources.
$ErrorActionPreference='Stop'
$build=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\build'))
$pointer=Join-Path $build 'river.path'
$work=Join-Path $build 'river'
if(Test-Path -LiteralPath $pointer){$work=(Get-Content -Raw -LiteralPath $pointer).Trim()}
$folder=Join-Path $work 'assets\alpine'
[void][IO.Directory]::CreateDirectory($folder)
$manifest=Get-Content -Raw -LiteralPath "$PSScriptRoot\alpine.json" | ConvertFrom-Json
foreach($item in $manifest.psobject.Properties){
    $name=$item.Name
    if($name -match '^[a-z0-9_]+_4k\.hdr$'){
        $url="HDRIs/hdr/4k/$name"
    } elseif($name -match '^([a-z0-9_]+)_(diff|nor_gl|arm)_([12]k)\.jpg$'){
        $url="Textures/jpg/$($Matches[3])/$($Matches[1])/$name"
    } else {throw "Unexpected asset name: $name"}
    $path=Join-Path $folder $name
    if(!(Test-Path -LiteralPath $path)){
        $temp=Join-Path $folder ([IO.Path]::GetRandomFileName())
        try {
            Invoke-WebRequest -UseBasicParsing -Uri "https://dl.polyhaven.org/file/ph-assets/$url" -OutFile $temp
            if((Get-FileHash -LiteralPath $temp).Hash -ne $item.Value){throw "Unexpected hash: $name"}
            Move-Item -LiteralPath $temp -Destination $path
        } finally {
            if(Test-Path -LiteralPath $temp){Remove-Item -LiteralPath $temp}
        }
    } elseif((Get-FileHash -LiteralPath $path).Hash -ne $item.Value){
        throw "Unexpected hash: $path"
    }
}
"Verified $(@($manifest.psobject.Properties).Count) River assets"
