param(
    [int]$VersionCode = 7,
    [string]$VersionName = "1.5",
    [string]$ReleaseNotes = "新增首次联网北京时间自动校时，连接页支持北京、纽约、伦敦等时区手动同步。",
    [string]$ToolRoot = "C:\Users\Liyh1\.local\share\android-build"
)

# 注意：PowerShell 5.1 在 Stop 模式下会把 native 程序写到 stderr 的
# 警告（如 javac 的引导类路径提示、Kotlin 警告）当成终止性错误。
# 因此这里使用 Continue，并在每个原生命令后用 Assert-Step 检查 $LASTEXITCODE。
$ErrorActionPreference = 'Continue'

$project = $PSScriptRoot
$workspace = Split-Path $project -Parent
$build = Join-Path $project 'app\build\manual'
$classes = Join-Path $build 'classes'
$generated = Join-Path $build 'generated'
$dex = Join-Path $build 'dex'
$webAssets = Join-Path $workspace 'DebugWeb\webapp'
$versionFile = Join-Path $workspace 'DebugWeb\version.json'

$buildTools = Join-Path $ToolRoot 'sdk\build-tools\35.0.0'
$androidJar = Join-Path $ToolRoot 'sdk\platforms\android-35\android.jar'
$gradleLib = Join-Path $ToolRoot 'gradle\gradle-8.7\lib'
$kotlinStdlib = Join-Path $gradleLib 'kotlin-stdlib-1.9.22.jar'
$annotations = Join-Path $gradleLib 'annotations-24.0.1.jar'
$jdk = Join-Path $ToolRoot 'jdk17\jdk17.0.21_1'
$java = Join-Path $jdk 'bin\java.exe'
$javac = Join-Path $jdk 'bin\javac.exe'
$keytool = Join-Path $jdk 'bin\keytool.exe'

$env:JAVA_HOME = $jdk
$env:Path = "$jdk\bin;$env:Path"

if (-not (Test-Path $webAssets)) {
    throw "Web assets directory not found: $webAssets"
}

New-Item -ItemType Directory -Force -Path $build, $classes, $generated, $dex | Out-Null

# 脚本不会自动清理 Kotlin 输出目录；源码中删除/改名的类会留下旧 .class，
# 并被 D8 一起打进 APK。每次构建前清空中间产物，保证包内容与当前源码一致。
if (Test-Path $classes) { Remove-Item -Recurse -Force $classes }
if (Test-Path $generated) { Remove-Item -Recurse -Force $generated }
if (Test-Path $dex) { Remove-Item -Recurse -Force $dex }
New-Item -ItemType Directory -Force -Path $classes, $generated, $dex | Out-Null

function Assert-Step([string]$name) {
    if ($LASTEXITCODE -ne 0) {
        throw "$name failed with exit code $LASTEXITCODE"
    }
}

Write-Host "== Preparing manifest ==" -ForegroundColor Cyan
$manifest = Join-Path $build 'AndroidManifest.xml'
[xml]$manifestXml = Get-Content -Raw (Join-Path $project 'app\src\main\AndroidManifest.xml')
$manifestXml.manifest.SetAttribute('package', 'com.stm32.health')
$manifestXml.Save($manifest)

Write-Host "== Compiling resources ==" -ForegroundColor Cyan
& "$buildTools\aapt2.exe" compile --dir (Join-Path $project 'app\src\main\res') -o (Join-Path $build 'compiled-res.zip')
Assert-Step 'Resource compilation'

Write-Host "== Linking resources and assets ==" -ForegroundColor Cyan
& "$buildTools\aapt2.exe" link `
    -I $androidJar `
    --manifest $manifest `
    -A $webAssets `
    --custom-package com.stm32.health `
    --java $generated `
    --min-sdk-version 23 `
    --target-sdk-version 35 `
    --version-code $VersionCode `
    --version-name $VersionName `
    --debug-mode `
    -o (Join-Path $build 'unsigned.apk') `
    (Join-Path $build 'compiled-res.zip')
Assert-Step 'Resource linking'

Write-Host "== Compiling R.java ==" -ForegroundColor Cyan
& $javac -source 8 -target 8 -Xlint:-options -encoding UTF-8 -classpath $androidJar -d $classes (Join-Path $generated 'com\stm32\health\R.java')
Assert-Step 'R.java compilation'

Write-Host "== Compiling Kotlin sources ==" -ForegroundColor Cyan
$sourceDir = Join-Path $project 'app\src\main\java\com\stm32\health'
$sources = Get-ChildItem -Path $sourceDir -Filter '*.kt' -File | ForEach-Object { $_.FullName }
if ($sources.Count -eq 0) {
    throw "No Kotlin sources found in $sourceDir"
}

# Kotlin 源文件默认按 UTF-8 读取；kotlinc 没有 -encoding 参数。
& $java -cp "$gradleLib\*" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler `
    -no-stdlib `
    -no-reflect `
    -jvm-target 1.8 `
    -classpath "$androidJar;$classes;$kotlinStdlib;$annotations" `
    -d $classes `
    $sources
Assert-Step 'Kotlin compilation'

Write-Host "== Building DEX ==" -ForegroundColor Cyan
$classFiles = Get-ChildItem -Path $classes -Recurse -Filter '*.class' | ForEach-Object { $_.FullName }
& $java -cp "$buildTools\lib\d8.jar" com.android.tools.r8.D8 `
    --lib $androidJar `
    --min-api 23 `
    --output $dex `
    $classFiles $kotlinStdlib
Assert-Step 'DEX compilation'

Write-Host "== Adding classes.dex to APK ==" -ForegroundColor Cyan
Push-Location $dex
try {
    & "$buildTools\aapt.exe" add (Join-Path $build 'unsigned.apk') classes.dex
    Assert-Step 'Adding classes.dex'
} finally {
    Pop-Location
}

Write-Host "== Aligning APK ==" -ForegroundColor Cyan
& "$buildTools\zipalign.exe" -f 4 (Join-Path $build 'unsigned.apk') (Join-Path $build 'aligned.apk')
Assert-Step 'APK alignment'

$keystore = Join-Path $build 'debug.keystore'
if (-not (Test-Path $keystore)) {
    Write-Host "== Creating debug keystore ==" -ForegroundColor Cyan
    & $keytool -genkeypair `
        -keystore $keystore `
        -storetype JKS `
        -storepass android `
        -keypass android `
        -alias androiddebugkey `
        -keyalg RSA `
        -keysize 2048 `
        -validity 10000 `
        -dname 'CN=Android Debug,O=Android,C=US'
    Assert-Step 'Debug key generation'
}

$output = Join-Path $project 'app\build\outputs\apk\debug'
New-Item -ItemType Directory -Force -Path $output | Out-Null
$apk = Join-Path $output 'app-debug.apk'

Write-Host "== Signing APK ==" -ForegroundColor Cyan
& "$buildTools\apksigner.bat" sign `
    --ks $keystore `
    --ks-pass pass:android `
    --key-pass pass:android `
    --out $apk `
    (Join-Path $build 'aligned.apk')
Assert-Step 'APK signing'

Write-Host "== Verifying APK ==" -ForegroundColor Cyan
& "$buildTools\apksigner.bat" verify --verbose $apk
Assert-Step 'APK signature verification'

& "$buildTools\aapt.exe" dump badging $apk | Select-String -Pattern "package:|application-label:|launchable-activity:|sdkVersion:|targetSdkVersion:"
Assert-Step 'APK package inspection'

$hash = (Get-FileHash $apk -Algorithm SHA256).Hash.ToLowerInvariant()
$apkInfo = Get-Item $apk
$versionInfo = [ordered]@{
    versionCode = $VersionCode
    versionName = $VersionName
    apk = 'app-debug.apk'
    size = $apkInfo.Length
    sha256 = $hash
    notes = $ReleaseNotes
    builtAt = $apkInfo.LastWriteTime.ToString('yyyy-MM-ddTHH:mm:ss')
}
$json = $versionInfo | ConvertTo-Json -Depth 4
[System.IO.File]::WriteAllText(
    $versionFile,
    $json,
    (New-Object System.Text.UTF8Encoding($false))
)

Write-Host ""
Write-Host "APK_PATH=$apk" -ForegroundColor Green
Write-Host "VERSION_FILE=$versionFile" -ForegroundColor Green
Write-Host "SHA256=$hash" -ForegroundColor Green
