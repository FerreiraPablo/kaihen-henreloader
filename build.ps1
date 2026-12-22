param(
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$devkitpro = $env:DEVKITPRO
if (-not $devkitpro -or $devkitpro -eq "/opt/devkitpro" -or -not (Test-Path $devkitpro)) {
    if (Test-Path "C:/devkitPro") {
        $devkitpro = "C:/devkitPro"
    }
}
$devkitpro = $devkitpro.Replace("\", "/")
$env:DEVKITPRO = $devkitpro

$prefix  = "$devkitpro/devkitA64/bin/aarch64-none-elf-"
$gcc     = "${prefix}gcc.exe"
$elf2nro = "$devkitpro/tools/bin/elf2nro.exe"
$nacptool = "$devkitpro/tools/bin/nacptool.exe"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $scriptDir

$target = "HenReloader"
$appName = "Hen Reloader"
$appAuthor = "FerreirPablo"
$appVersion = "1.1.0"

if ($Clean) {
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue build, "$target.nro"
    exit 0
}

if (-not (Test-Path "build")) {
    New-Item -ItemType Directory -Path "build" | Out-Null
}

$cflags = @(
    "-mcpu=cortex-a78c+crypto", "-mtp=soft", "-fPIE",
    "-std=gnu11", "-O2", "-Wall", "-Wextra",
    "-ffunction-sections", "-fdata-sections",
    "-D__SWITCH__", "-D__SWITCH2__",
    "-I$devkitpro/portlibs/switch2/include",
    "-I$devkitpro/libounce/include"
)

Write-Host "Compiling src/main.c..."
& $gcc $cflags -c "src/main.c" -o "build/main.o"
if ($LASTEXITCODE -ne 0) { exit 1 }

$ldflags = @(
    "-mcpu=cortex-a78c+crypto", "-mtp=soft", "-fPIE",
    "-specs=$devkitpro/libounce/switch.specs",
    "-Wl,--gc-sections"
)
$libs = @(
    "-L$devkitpro/portlibs/switch2/lib",
    "-L$devkitpro/libounce/lib",
    "-lkaihen",
    "-lounce_core"
)

Write-Host "Linking build/$target.elf..."
& $gcc $ldflags "build/main.o" $libs -o "build/$target.elf"
if ($LASTEXITCODE -ne 0) { exit 1 }

Write-Host "Creating $target.nacp ($appName by $appAuthor)..."
& $nacptool --create $appName $appAuthor $appVersion "build/$target.nacp"
if ($LASTEXITCODE -ne 0) { exit 1 }

Write-Host "Creating $target.nro..."
& $elf2nro "build/$target.elf" "$target.nro" "--icon=icon.jpg" "--nacp=build/$target.nacp"
if ($LASTEXITCODE -ne 0) { exit 1 }

$size = (Get-Item "$target.nro").Length
Write-Host "Build successful: $target.nro ($size bytes)" -ForegroundColor Green
