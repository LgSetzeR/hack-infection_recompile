$ErrorActionPreference = 'Continue'
$port = Split-Path -Parent $MyInvocation.MyCommand.Path
$log  = Join-Path $port 'build.log'
"=== $(Get-Date) ===" | Out-File $log -Encoding utf8
function Log($m){ Write-Host $m; $m | Out-File $log -Append -Encoding utf8 }
function Has($cmd){ $null -ne (Get-Command $cmd -ErrorAction SilentlyContinue) }
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
function VsPath { if (Test-Path $vswhere) { & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath } }

Log '[1/3] Verificando ferramentas...'
if (-not (Has git))   { Log 'Instalando Git...';   winget install -e --id Git.Git --accept-package-agreements --accept-source-agreements --silent | Out-Null }
if (-not (Has cmake)) { Log 'Instalando CMake...'; winget install -e --id Kitware.CMake --accept-package-agreements --accept-source-agreements --silent | Out-Null }
if (-not (Has ninja)) { Log 'Instalando Ninja...'; winget install -e --id Ninja-build.Ninja --accept-package-agreements --accept-source-agreements --silent | Out-Null }
if (-not (VsPath)) {
  Log 'Instalando Visual Studio 2022 Build Tools (C++). Demora ~10-20 min e pode pedir permissao de administrador...'
  winget install -e --id Microsoft.VisualStudio.2022.BuildTools --accept-package-agreements --accept-source-agreements --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended" | Out-Null
}
$clang = "${env:ProgramFiles}\LLVM\bin\clang-cl.exe"
if (-not (Test-Path $clang)) {
  Log 'Instalando LLVM/Clang (so na 1a vez)...'
  winget install -e --id LLVM.LLVM --accept-package-agreements --accept-source-agreements --silent | Out-Null
}
$env:Path = [Environment]::GetEnvironmentVariable('Path','Machine') + ';' + [Environment]::GetEnvironmentVariable('Path','User')
$vs = VsPath
if (-not $vs) { Log 'ERRO: Visual Studio Build Tools nao encontrado apos instalacao.'; exit 1 }
Log "VS: $vs"
foreach($t in 'git','cmake','ninja'){ if(-not (Has $t)){ Log "ERRO: $t nao encontrado no PATH"; exit 1 } }

$wvLib = "$port\third_party\webview2\build\native\x64\WebView2LoaderStatic.lib"
if (-not (Test-Path $wvLib)) {
  Log 'Baixando WebView2 SDK (so na 1a vez)...'
  $zip = "$port\third_party\webview2.zip"
  New-Item -ItemType Directory -Force "$port\third_party\webview2" | Out-Null
  try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    Invoke-WebRequest -UseBasicParsing -Uri 'https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2903.40' -OutFile $zip
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::ExtractToDirectory($zip, "$port\third_party\webview2")
  } catch { Log "ERRO baixando WebView2: $_" }
  if (-not (Test-Path $wvLib)) { Log 'ERRO: WebView2 SDK nao encontrado.'; exit 1 }
}
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$jobs = [Math]::Max(2, [Environment]::ProcessorCount - 2)
$pcsx2 = "$port\third_party\pcsx2\pcsx2"
$common = "-G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_RUNTIME_LOGS=OFF -DPS2X_ENABLE_SCCACHE=OFF -DPS2X_PCSX2_SRC_DIR=`"$pcsx2`""

function Build($bdir, $extra, $label) {
  Log "[2/3] Configurando ($label)..."
  $cfg = "cmake -S `"$port\src`" -B `"$bdir`" $common $extra"
  cmd /c "`"$vcvars`" >nul && $cfg" 2>&1 | Out-File $log -Append -Encoding utf8
  Log "[3/3] Compilando ($label) com $jobs threads (progresso como [N/Total]; a 1a vez demora)..."
  # The game must be closed: a running ps2EntryRunner.exe cannot be overwritten and the link fails ("permission denied").
  while (Get-Process ps2EntryRunner -ErrorAction SilentlyContinue) {
    Log 'O jogo (ps2EntryRunner.exe) esta aberto: feche-o e aperte uma tecla para continuar a compilacao.'
    cmd /c pause | Out-Null
  }
  cmd /c "`"$vcvars`" >nul && cmake --build `"$bdir`" --target ps2EntryRunner -j $jobs" 2>&1 | ForEach-Object { Write-Host $_; "$_" | Out-File $log -Append -Encoding utf8 }
  $ok = $LASTEXITCODE -eq 0
  $exe = Get-ChildItem $bdir -Recurse -Filter ps2EntryRunner.exe -ErrorAction SilentlyContinue | Select-Object -First 1
  if (-not $ok) { Log "ERRO: a compilacao ($label) falhou (codigo $LASTEXITCODE); o executavel antigo continua la. Veja build.log."; return $null }
  return $exe
}
# GPU (Vulkan, paraLLEl-GS): 1C_COMPILAR_GPU.bat compila so esta versao, em build-gpu, com o Clang.
if ($env:PS2X_BUILD_GPU -eq '1') {
  $pgs = "$port\third_party\parallel-gs"
  if (-not (Test-Path "$pgs\Granite\third_party\volk\volk.c")) {
    Log 'Baixando o paraLLEl-GS (desenho pela GPU em Vulkan; so na 1a vez)...'
    git config --global core.longpaths true
    if (Test-Path $pgs) { Remove-Item $pgs -Recurse -Force }
    cmd /c "git clone --recursive --depth 1 --shallow-submodules https://github.com/Arntzen-Software/parallel-gs `"$pgs`"" 2>&1 | Out-File $log -Append -Encoding utf8
  }
  if (-not (Test-Path "$pgs\Granite\third_party\volk\volk.c")) { Log 'GPU FALHOU: nao consegui baixar o paraLLEl-GS (veja build.log)'; exit 1 }
  $g = Build "$port\build-gpu" "-DCMAKE_C_COMPILER=`"$clang`" -DCMAKE_CXX_COMPILER=`"$clang`" -DPS2X_PGS_DIR=`"$pgs`"" 'GPU/Clang'
  $g = Get-ChildItem "$port\build-gpu" -Recurse -Filter ps2EntryRunner.exe -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($g) { Log "GPU OK: $($g.FullName)" } else { Log 'GPU FALHOU: veja build.log' }
  exit 0
}
$exe = $null
# MSVC primeiro: e o compilador testado para este port (o Clang fica como alternativa).
$exe = Build "$port\build" '' 'MSVC'
if (-not $exe -and (Test-Path $clang)) {
  Log 'MSVC falhou; tentando com Clang...'
  $exe = Build "$port\build-clang" "-DCMAKE_C_COMPILER=`"$clang`" -DCMAKE_CXX_COMPILER=`"$clang`"" 'Clang'
}
# Clang (codigo mais rapido): compila tambem em build-clang quando pedido (1B_COMPILAR_CLANG.bat) ou quando ja existe um
# executavel la, para ele nunca ficar desatualizado. Os .bat de rodar preferem o executavel do Clang.
$clangExe = Get-ChildItem "$port\build-clang" -Recurse -Filter ps2EntryRunner.exe -ErrorAction SilentlyContinue | Select-Object -First 1
if ((Test-Path $clang) -and ($env:PS2X_BUILD_CLANG -eq '1' -or $clangExe)) {
  $before = if ($clangExe) { $clangExe.LastWriteTime } else { [datetime]::MinValue }
  $c = Build "$port\build-clang" "-DCMAKE_C_COMPILER=`"$clang`" -DCMAKE_CXX_COMPILER=`"$clang`"" 'Clang'
  $c = Get-ChildItem "$port\build-clang" -Recurse -Filter ps2EntryRunner.exe -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($c) { Log "CLANG OK: $($c.FullName) ($($c.LastWriteTime))" } else { Log 'CLANG FALHOU: veja build.log (os .bat usam o executavel do MSVC)' }
}
if ($exe) { Log "SUCESSO: $($exe.FullName)" } else { Log 'FALHOU: veja build.log' }
