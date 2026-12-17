param(
    [string]$PdbName = "Taskbar.pdb",
    [string]$Guid = "{786A3A16-1D8F-A48D-74B7-D7EE48508A9D}",
    [int]$Age = 1
)

$ErrorActionPreference = "Stop"
$repoRoot = Split-Path $PSScriptRoot -Parent
$headerPath = Join-Path $repoRoot "src/taskbar_symbols.generated.h"

# Always start from a safe, unsupported header. A partial symbol match must
# never enable Explorer private offsets.
$fallbackHeader = @(
    "#pragma once",
    "#include <cstdint>",
    "namespace traywhite::symbols {",
    "inline constexpr bool kAvailable = false;",
    'inline constexpr wchar_t kPdbGuid[] = L"";',
    "inline constexpr std::uint32_t kPdbAge = 0;",
    "inline constexpr std::uintptr_t kCTaskBandVtable = 0;",
    "inline constexpr std::uintptr_t kCSecondaryTaskBandVtable = 0;",
    "inline constexpr std::uintptr_t kCTaskBandGetTaskbarHost = 0;",
    "inline constexpr std::uintptr_t kCSecondaryTaskBandGetTaskbarHost = 0;",
    "inline constexpr std::uintptr_t kTaskbarHostFrameHeight = 0;",
    "inline constexpr std::uintptr_t kRefCountBaseDecref = 0;",
    "}"
)
Set-Content -Path $headerPath -Value $fallbackHeader -Encoding utf8

$symbolIndex = (($Guid -replace "[^0-9A-Fa-f]", "").ToUpperInvariant()) + $Age.ToString("X")
$uri = "https://msdl.microsoft.com/download/symbols/$PdbName/$symbolIndex/$PdbName"
$outFile = Join-Path $env:RUNNER_TEMP $PdbName

Write-Host "Checking Microsoft public symbol server for target Taskbar PDB."
Write-Host "PDB: $PdbName"
Write-Host "GUID: $Guid"
Write-Host "Age: $Age"
Write-Host "Symbol index: $symbolIndex"
Write-Host "URL: $uri"

try {
    Invoke-WebRequest -Uri $uri -OutFile $outFile -UseBasicParsing
    $file = Get-Item $outFile
    if ($file.Length -lt 4096) {
        throw "Downloaded PDB is unexpectedly small ($($file.Length) bytes)."
    }
    Write-Host "TASKBAR_PDB_AVAILABLE=true"
    Write-Host "Downloaded PDB size: $($file.Length) bytes"

    $llvmTool = Get-Command llvm-pdbutil.exe -ErrorAction SilentlyContinue
    if (-not $llvmTool) {
        Write-Host "llvm-pdbutil not found; installing LLVM in the disposable CI runner."
        choco install llvm --yes --no-progress
        $candidate = Join-Path $env:ProgramFiles "LLVM\bin\llvm-pdbutil.exe"
        if (Test-Path $candidate) {
            $llvmPath = $candidate
        } else {
            $llvmTool = Get-Command llvm-pdbutil.exe -ErrorAction SilentlyContinue
            if ($llvmTool) { $llvmPath = $llvmTool.Source }
        }
    } else {
        $llvmPath = $llvmTool.Source
    }

    if (-not $llvmPath -or -not (Test-Path $llvmPath)) {
        throw "llvm-pdbutil.exe is unavailable; retaining the fail-closed symbol header."
    }

    $globalDumpFile = Join-Path $env:RUNNER_TEMP "taskbar-globals.txt"
    $typeDumpFile = Join-Path $env:RUNNER_TEMP "taskbar-types.txt"
    $publicDumpFile = Join-Path $env:RUNNER_TEMP "taskbar-publics.txt"
    $prettyDumpFile = Join-Path $env:RUNNER_TEMP "taskbar-pretty.txt"
    $prettyGlobalsFile = Join-Path $env:RUNNER_TEMP "taskbar-pretty-globals.txt"
    $moduleSymbolsFile = Join-Path $env:RUNNER_TEMP "taskbar-module-symbols.txt"
    $prettyModuleSymbolsFile = Join-Path $env:RUNNER_TEMP "taskbar-pretty-module-symbols.txt"
    $externalsFile = Join-Path $env:RUNNER_TEMP "taskbar-externals.txt"

    & $llvmPath dump -globals $outFile 2>&1 | Out-File -FilePath $globalDumpFile -Encoding utf8
    & $llvmPath dump -types $outFile 2>&1 | Out-File -FilePath $typeDumpFile -Encoding utf8
    & $llvmPath dump -publics $outFile 2>&1 | Out-File -FilePath $publicDumpFile -Encoding utf8
    & $llvmPath pretty -classes -include-types="CTaskBand|CSecondaryTaskBand|TaskbarHost" $outFile 2>&1 |
        Out-File -FilePath $prettyDumpFile -Encoding utf8
    & $llvmPath pretty -globals -include-symbols="CTaskBand|CSecondaryTaskBand|TaskbarHost|_Ref_count_base" $outFile 2>&1 |
        Out-File -FilePath $prettyGlobalsFile -Encoding utf8
    & $llvmPath dump -symbols $outFile 2>&1 |
        Out-File -FilePath $moduleSymbolsFile -Encoding utf8
    & $llvmPath pretty -module-syms -include-symbols="GetTaskbarHost|FrameHeight|_Decref|ITaskListWndSite" $outFile 2>&1 |
        Out-File -FilePath $prettyModuleSymbolsFile -Encoding utf8
    & $llvmPath pretty -externals -include-symbols="GetTaskbarHost|FrameHeight|_Decref|ITaskListWndSite" $outFile 2>&1 |
        Out-File -FilePath $externalsFile -Encoding utf8

    $publicSymbols = [System.Collections.Generic.Dictionary[string, uint32]]::new([System.StringComparer]::Ordinal)
    foreach ($line in Get-Content $externalsFile) {
        $parsed = [regex]::Match($line, '^\s*public\s+\[(0x[0-9A-Fa-f]+)\]\s+(.+)$')
        if ($parsed.Success) {
            $rva = [Convert]::ToUInt32($parsed.Groups[1].Value.Substring(2), 16)
            $name = $parsed.Groups[2].Value.Trim()
            $publicSymbols[$name] = $rva
        }
    }

    $requiredSymbols = [ordered]@{
        kCTaskBandVtable = '??_7CTaskBand@@6BITaskListWndSite@@@'
        kCSecondaryTaskBandVtable = '??_7CSecondaryTaskBand@@6BITaskListWndSite@@@'
        kCTaskBandGetTaskbarHost = '?GetTaskbarHost@CTaskBand@@UEBA?AV?$shared_ptr@VTaskbarHost@@@std@@XZ'
        kCSecondaryTaskBandGetTaskbarHost = '?GetTaskbarHost@CSecondaryTaskBand@@UEBA?AV?$shared_ptr@VTaskbarHost@@@std@@XZ'
        kTaskbarHostFrameHeight = '?FrameHeight@TaskbarHost@@QEBAHXZ'
        kRefCountBaseDecref = '?_Decref@_Ref_count_base@std@@QEAAXXZ'
    }

    $resolved = @{}
    foreach ($entry in $requiredSymbols.GetEnumerator()) {
        if ($publicSymbols.ContainsKey($entry.Value)) {
            $resolved[$entry.Key] = $publicSymbols[$entry.Value]
            Write-Host ("PDB_RVA[{0}]=0x{1:X8}" -f $entry.Key, $publicSymbols[$entry.Value])
        } else {
            Write-Host "PDB_RVA[$($entry.Key)]=MISSING"
        }
    }

    if ($resolved.Count -eq $requiredSymbols.Count) {
        $headerLines = @(
            "#pragma once",
            "#include <cstdint>",
            "namespace traywhite::symbols {",
            "inline constexpr bool kAvailable = true;",
            ('inline constexpr wchar_t kPdbGuid[] = L"{0}";' -f $Guid),
            ("inline constexpr std::uint32_t kPdbAge = {0};" -f $Age)
        )
        foreach ($entry in $requiredSymbols.GetEnumerator()) {
            $headerLines += ("inline constexpr std::uintptr_t {0} = 0x{1:X8};" -f $entry.Key, $resolved[$entry.Key])
        }
        $headerLines += "}"
        Set-Content -Path $headerPath -Value $headerLines -Encoding utf8
        Write-Host "TASKBAR_SYMBOL_HEADER_GENERATED=true"
        Get-Content $headerPath | ForEach-Object { Write-Host "HEADER $_" }
    } else {
        Write-Host "TASKBAR_SYMBOL_HEADER_GENERATED=false (fail-closed fallback retained)"
    }

    $targetMethods = @(
        "CTaskBand::CTaskBand",
        "CSecondaryTaskBand::InitModelAndHost",
        "TaskbarHost::TryLoadTaskbarFrameFromXamlExtension",
        "TaskbarHost::SetTheme",
        "XamlRoot"
    )
    foreach ($term in $targetMethods) {
        $globalHits = @(Select-String -Path $globalDumpFile -Pattern ([regex]::Escape($term)) | Select-Object -First 6)
        $publicHits = @(Select-String -Path $publicDumpFile -Pattern ([regex]::Escape($term)) | Select-Object -First 6)
        Write-Host "PDB_METHOD[$term] global=$($globalHits.Count -gt 0) public=$($publicHits.Count -gt 0)"
        foreach ($line in $globalHits) { Write-Host "  GLOBAL $($line.Line)" }
        foreach ($line in $publicHits) { Write-Host "  PUBLIC $($line.Line)" }
    }

    foreach ($term in @("CTaskBand", "CSecondaryTaskBand", "TaskbarHost", "_Ref_count_base")) {
        $hits = @(Select-String -Path $globalDumpFile -Pattern ([regex]::Escape($term)) | Select-Object -First 8)
        Write-Host "PDB_GLOBAL_SYMBOL[$term]=$($hits.Count -gt 0)"
        foreach ($line in $hits) { Write-Host "  $($line.Line)" }
    }
    $typeHits = @(Select-String -Path $typeDumpFile -Pattern "CTaskBand|CSecondaryTaskBand|TaskbarHost" | Select-Object -First 12)
    Write-Host "PDB_TASKBAR_TYPES_FOUND=$($typeHits.Count -gt 0)"
} catch {
    $status = $null
    if ($_.Exception.Response -and $_.Exception.Response.StatusCode) {
        $status = [int]$_.Exception.Response.StatusCode
    }
    Write-Host "TASKBAR_SYMBOL_INSPECTION_ERROR=$($_.Exception.Message)"
    if ($status) { Write-Host "HTTP status: $status" }
    Write-Host "TASKBAR_SYMBOL_HEADER_GENERATED=false (fail-closed fallback retained)"
}
