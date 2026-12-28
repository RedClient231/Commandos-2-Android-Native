param(
    [string]$Opt = "-O2",
    [switch]$Clean,
    [switch]$Full,
    [string]$GameDir = $(if ($env:COMM2_GAME_DIR) { $env:COMM2_GAME_DIR } else { "C:\GOG Games\Commandos 2" }),
    [string]$SdlDir  = $(if ($env:SDL2_ANDROID_DIR) { $env:SDL2_ANDROID_DIR } else { "" })
)
$ErrorActionPreference = "Stop"

$Root       = $PSScriptRoot
$Mm2Root    = Join-Path (Split-Path $Root -Parent) "mm2-android"
$AndroidDir = "$Root\android"
$AppMain    = "$AndroidDir\app\src\main"
if ($SdlDir) {
    $SdlJavaDir = "$SdlDir\android-project\app\src\main\java\org\libsdl\app"
    $SdlSo      = if ($env:SDL2_SO) { $env:SDL2_SO } else { "$SdlDir\build\arm64-v8a\libSDL2.so" }
} elseif (Test-Path "$Root\third_party\SDL2-2.30.11") {
    $SdlJavaDir = "$Root\third_party\SDL2-2.30.11\android-project\app\src\main\java\org\libsdl\app"
    $SdlSo      = "$Root\build\sdl2_arm64\libSDL2.so"
} else {
    $SdlJavaDir = "$Mm2Root\third_party\SDL2-2.30.11\android-project\app\src\main\java\org\libsdl\app"
    $SdlSo      = "$Mm2Root\build\sdl2_arm64\libSDL2.so"
}
$BuildApk   = "$Root\build\apk"
$DistDir    = "$Root\dist"

$SdkRoot = $env:ANDROID_HOME
if (-not $SdkRoot) { $SdkRoot = $env:ANDROID_SDK_ROOT }
if (-not $SdkRoot) { $SdkRoot = Join-Path $env:LOCALAPPDATA "Android\Sdk" }
$NdkRoot = (Get-ChildItem "$SdkRoot\ndk" -Directory | Sort-Object Name -Descending | Select-Object -First 1).FullName
$NdkBin  = "$NdkRoot\toolchains\llvm\prebuilt\windows-x86_64\bin"
$BuildTools  = (Get-ChildItem "$SdkRoot\build-tools" -Directory | Sort-Object Name -Descending | Select-Object -First 1).FullName
$PlatformDir = (Get-ChildItem "$SdkRoot\platforms" -Directory | Sort-Object Name -Descending | Select-Object -First 1).FullName
$AndroidJar  = "$PlatformDir\android.jar"

$JavaHome = $env:JAVA_HOME
if (-not $JavaHome -or -not (Test-Path "$JavaHome\bin\javac.exe")) {
    $JavaHome = (Get-ChildItem "C:\Program Files\Microsoft\jdk-*" -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | Select-Object -First 1).FullName
}
$JavaBin = "$JavaHome\bin"
$env:JAVA_HOME = $JavaHome
$env:PATH = "$JavaBin;$env:PATH"

$Py = $env:PYTHON_EXE
if (-not $Py) {
    $pyCmd = Get-Command python -ErrorAction SilentlyContinue
    if ($pyCmd) { $Py = $pyCmd.Source }
}
if (-not $Py) {
    $pyFound = Get-ChildItem "$env:LOCALAPPDATA\Programs\Python\Python*\python.exe" -ErrorAction SilentlyContinue |
               Sort-Object FullName -Descending | Select-Object -First 1
    if ($pyFound) { $Py = $pyFound.FullName } else { $Py = "python" }
}
$LlvmStrip  = "$NdkBin\llvm-strip.exe"
$Aapt2      = "$BuildTools\aapt2.exe"
$D8         = "$BuildTools\d8.bat"
$ZipAlign   = "$BuildTools\zipalign.exe"
$ApkSigner  = "$BuildTools\apksigner.bat"
$Javac      = "$JavaBin\javac.exe"
$Keytool    = "$JavaBin\keytool.exe"

Write-Host "=== [1/5] Compiling libmain.so (arm64-v8a, C++20 $Opt) ==="
$pyArgs = @("$Root\tools\build_parallel.py", "--target", "android", "--opt=$Opt")
if ($Clean) { $pyArgs += "--clean" }
& $Py @pyArgs
if ($LASTEXITCODE -ne 0) { throw "libmain.so build failed ($LASTEXITCODE)" }

$MainSo = "$Root\build\android\libmain.so"
$StrippedMain = "$Root\build\android\libmain_stripped.so"
Copy-Item $MainSo $StrippedMain -Force
& $LlvmStrip "--strip-unneeded" $StrippedMain
if ($LASTEXITCODE -ne 0) { throw "llvm-strip failed" }

if (Test-Path $BuildApk) { Remove-Item -Recurse -Force $BuildApk }
New-Item -ItemType Directory -Force -Path "$BuildApk\gen", "$BuildApk\classes", "$BuildApk\dex", $DistDir | Out-Null

Write-Host "=== [2/5] Compiling resources & manifest via aapt2 ==="
& $Aapt2 compile --dir "$AppMain\res" -o "$BuildApk\res.zip"
if ($LASTEXITCODE -ne 0) { throw "aapt2 compile failed" }
& $Aapt2 link -I $AndroidJar --manifest "$AppMain\AndroidManifest.xml" --java "$BuildApk\gen" -o "$BuildApk\base.apk" "$BuildApk\res.zip"
if ($LASTEXITCODE -ne 0) { throw "aapt2 link failed" }

Write-Host "=== [3/5] Compiling SDL2 + Comm2Activity Java classes & DEXing via d8 ==="
$JavaFiles = @("$BuildApk\gen\com\comm2\port\R.java", "$AppMain\java\com\comm2\port\Comm2Activity.java")
$JavaFiles += (Get-ChildItem $SdlJavaDir -Filter "*.java" | ForEach-Object { $_.FullName })
& $Javac --release 11 -encoding UTF-8 -classpath $AndroidJar -d "$BuildApk\classes" @JavaFiles
if ($LASTEXITCODE -ne 0) { throw "javac failed" }

$ClassFiles = Get-ChildItem "$BuildApk\classes" -Recurse -Filter "*.class" | ForEach-Object { $_.FullName }
& $D8 --release --min-api 26 --lib $AndroidJar --output "$BuildApk\dex" @ClassFiles
if ($LASTEXITCODE -ne 0) { throw "d8 failed" }

$Keystore = "$Root\comm2-debug.jks"
if (-not (Test-Path $Keystore)) {
    & $Keytool -genkeypair -v -keystore $Keystore -storepass comm2port -keypass comm2port `
        -alias comm2 -keyalg RSA -keysize 2048 -validity 10000 `
        -dname "CN=Commandos 2 Android Port, OU=StaticLift, O=Local, L=Local, ST=NA, C=US"
    if ($LASTEXITCODE -ne 0) { throw "keytool failed" }
}

Write-Host "=== [4/5] Packing & signing light APK (dist\comm2-arm64.apk) ==="
& "$JavaBin\java.exe" "$AndroidDir\PackApk.java" "$BuildApk\base.apk" "$BuildApk\packed.apk" "$BuildApk\dex\classes.dex" $SdlSo $StrippedMain
if ($LASTEXITCODE -ne 0) { throw "PackApk (light) failed" }

& $ZipAlign -p -f 4 "$BuildApk\packed.apk" "$BuildApk\aligned.apk"
if ($LASTEXITCODE -ne 0) { throw "zipalign (light) failed" }

$LightApk = "$DistDir\comm2-arm64.apk"
& $ApkSigner sign --ks $Keystore --ks-pass pass:comm2port --key-pass pass:comm2port --ks-key-alias comm2 --out $LightApk "$BuildApk\aligned.apk"
if ($LASTEXITCODE -ne 0) { throw "apksigner (light) failed" }
Write-Host "=== LIGHT APK READY: $LightApk ($([Math]::Round((Get-Item $LightApk).Length / 1MB, 2)) MB) ==="

if ($Full) {
    if (-not (Test-Path "$GameDir\DATA.PCK")) {
        throw "GameDir does not contain DATA.PCK: $GameDir"
    }
    Write-Host "=== [5/5] Packing, zipaligning & signing FULL standalone APK (dist\comm2-arm64-full.apk) ==="
    & "$JavaBin\java.exe" -Xmx1024m "$AndroidDir\PackApk.java" "$BuildApk\base.apk" "$BuildApk\packed_full.apk" "$BuildApk\dex\classes.dex" $SdlSo $StrippedMain $GameDir
    if ($LASTEXITCODE -ne 0) { throw "PackApk (full) failed" }

    Write-Host "  Running zipalign on full APK..."
    & $ZipAlign -p -f 4 "$BuildApk\packed_full.apk" "$BuildApk\aligned_full.apk"
    if ($LASTEXITCODE -ne 0) { throw "zipalign (full) failed" }
    Remove-Item -Force "$BuildApk\packed_full.apk"

    Write-Host "  Signing full APK via apksigner..."
    $FullApk = "$DistDir\comm2-arm64-full.apk"
    & $ApkSigner -JXmx2048m sign --ks $Keystore --ks-pass pass:comm2port --key-pass pass:comm2port --ks-key-alias comm2 --out $FullApk "$BuildApk\aligned_full.apk"
    if ($LASTEXITCODE -ne 0) { throw "apksigner (full) failed" }
    Remove-Item -Force "$BuildApk\aligned_full.apk"

    Write-Host "=== FULL APK READY: $FullApk ($([Math]::Round((Get-Item $FullApk).Length / 1MB, 2)) MB) ==="
}
