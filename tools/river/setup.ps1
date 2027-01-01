# Install dependencies into the ignored build tree. No game, global npm, or desktop settings.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$NvidiaDir,
    [string]$Portraits
)
$ErrorActionPreference='Stop'
$build=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\build'))
$pointer=Join-Path $build 'river.path'
$work=Join-Path $build 'river'
if(Test-Path -LiteralPath $pointer){$work=(Get-Content -Raw -LiteralPath $pointer).Trim()}
$assets=Join-Path $work 'assets'
$runtime=Join-Path $work 'runtime'
foreach($dir in @($assets,$runtime)){[void][IO.Directory]::CreateDirectory($dir)}
$scan='https://raw.githubusercontent.com/mrdoob/three.js/r180/examples/models/gltf/LeePerrySmith'
$files=@{
    'LeePerrySmith_License.txt'='7CF4DA43A6AE6D32F7F7D063FE129A19468AF6F4FE7C53B937F83959709FCB50'
    'LeePerrySmith.glb'='402B8A8AC9F03232E6D64B5962929703A069DAF99D3C49AC8EB0E48BEDC9C576'
    'Map-COL.jpg'='E976D73B31407F8D0967412BF468019ED26A5D5A32CF5811AABFF7E816458A65'
    'Infinite-Level_02_Tangent_SmoothUV.jpg'='36925E51AD9B324B94E8FAF4692DA1B4132809F2762BB8D5BD549FFD215D4CA6'
}
foreach($key in $files.Keys){
    $target=Join-Path $assets $key
    if(!(Test-Path -LiteralPath $target)){Invoke-WebRequest -Uri "$scan/$key" -OutFile $target}
    if ((Get-FileHash -LiteralPath $target).Hash -ne $files[$key]){throw "Unexpected hash for $key"}
}
if($Portraits){ Copy-Item -LiteralPath $Portraits -Destination "$assets\portraits.png" }
foreach($key in @('package.json','package-lock.json')){Copy-Item -LiteralPath "$PSScriptRoot\$key" -Destination $work}
npm.cmd ci --prefix $work --ignore-scripts --no-audit --no-fund
if ($LASTEXITCODE) {throw 'npm ci failed'}
foreach($key in @('nrhost.exe','dxgi.dll','banana.nvngx.dll')){
    Copy-Item -LiteralPath "$build\Release\$key" -Destination $runtime
}
foreach($key in @('sl.common.dll','sl.dlss.dll','sl.interposer.dll','nvngx_dlss.dll','nvngx_dlssnr.dll')){
    Copy-Item -LiteralPath "$NvidiaDir\$key" -Destination $runtime
}
"Prepared $work"
