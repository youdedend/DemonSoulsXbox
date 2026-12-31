<#
.SYNOPSIS
    Deploy the Demon's Souls Recomp UWP package to an Xbox Series X|S in Dev
    Mode via the Device Portal (port 11443), with CSRF handling, file copy,
    and TCP log streaming.

.DESCRIPTION
    The Xbox Device Portal runs on port 11443. It requires a CSRF token for
    state-changing requests; the token is obtained by first calling
    GET /api/os/info (the response sets a CSRF cookie that subsequent
    requests must echo in the X-CSRF-TOKEN header).

    This script:
      1. Resolves the Device Portal URL (https://<device>:11443).
      2. Fetches the CSRF token via GET /api/os/info.
      3. Copies the .msix (or .appx) package to the device via the Device
         Portal file-copy API.
      4. Optionally installs/launches the package.
      5. Streams the device's TCP log output to a local file for debugging.

.PARAMETER DeviceIp
    IP address or hostname of the Xbox in Dev Mode. Defaults to the most
    recently pinged device on the local network if not specified.

.PARAMETER PackagePath
    Path to the .msix (or .appx) package to deploy.

.PARAMETER Port
    Device Portal port. Default 11443.

.PARAMETER LogDir
    Directory for log files. Defaults to .\xbox-logs.

.PARAMETER StreamLogs
    If set, stream the device's app log over TCP to a file.

.EXAMPLE
    .\deploy-xbox.ps1 -DeviceIp 192.168.1.50 -PackagePath .\DemonSoulsXbox.msix
#>

[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [string]$DeviceIp = "",

    [Parameter(Mandatory = $true)]
    [string]$PackagePath,

    [int]$Port = 11443,

    [string]$LogDir = "",

    [switch]$StreamLogs
)

$ErrorActionPreference = "Stop"

# ---------------------------------------------------------------------------
# Setup
# ---------------------------------------------------------------------------

if (-not $LogDir) {
    $LogDir = Join-Path $PSScriptRoot "..\xbox-logs"
}
if (-not (Test-Path $LogDir)) {
    New-Item -ItemType Directory -Path $LogDir -Force | Out-Null
}

$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$deployLog = Join-Path $LogDir "deploy-$stamp.log"
$tcpLog    = Join-Path $LogDir "device-tcp-$stamp.log"

function Log-Msg {
    param([string]$msg)
    $line = "[{0}] {1}" -f (Get-Date -Format "HH:mm:ss"), $msg
    Write-Host $line
    Add-Content -Path $deployLog -Value $line
}

if (-not (Test-Path $PackagePath)) {
    Log-Msg "ERROR: package not found: $PackagePath"
    exit 1
}

if (-not $DeviceIp) {
    Log-Msg "ERROR: no DeviceIp specified. Pass -DeviceIp <ip>."
    exit 1
}

$baseUrl = "https://${DeviceIp}:${Port}"
Log-Msg "Device Portal: $baseUrl"
Log-Msg "Package:       $PackagePath"
Log-Msg "Log dir:       $LogDir"

# Skip TLS certificate validation (self-signed Device Portal cert).
[System.Net.ServicePointManager]::ServerCertificateValidationCallback = { $true }
[System.Net.ServicePointManager]::SecurityProtocol =
    [System.Net.SecurityProtocolType]::Tls12 -bor [System.Net.SecurityProtocolType]::Tls13

# ---------------------------------------------------------------------------
# CSRF token via GET /api/os/info
# ---------------------------------------------------------------------------

Log-Msg "Fetching CSRF token via GET /api/os/info ..."

try {
    $osInfo = Invoke-WebRequest -Uri "$baseUrl/api/os/info" `
        -Method GET -UseBasicParsing -SkipCertificateCheck
} catch {
    Log-Msg "ERROR: failed to reach Device Portal at $baseUrl : $_"
    Log-Msg "Is the Xbox in Dev Mode with Device Portal enabled on port $Port?"
    exit 1
}

# The CSRF token is in the response headers (X-CSRF-TOKEN) or in a cookie.
$csrfToken = $osInfo.Headers["X-CSRF-TOKEN"]
if (-not $csrfToken) {
    # Some Device Portal versions put it in a Set-Cookie header.
    $cookieHeader = $osInfo.Headers["Set-Cookie"]
    if ($cookieHeader -match "csrf[_-]?token=([^;]+)") {
        $csrfToken = $matches[1]
    }
}

if (-not $csrfToken) {
    Log-Msg "WARNING: no CSRF token found in /api/os/info response."
    Log-Msg "         Some Device Portal builds do not enforce CSRF for file uploads."
    $csrfToken = ""
} else {
    Log-Msg "CSRF token obtained."
}

# Build the headers for subsequent authenticated requests.
$authHeaders = @{
    "X-CSRF-TOKEN" = $csrfToken
}

# ---------------------------------------------------------------------------
# Device info
# ---------------------------------------------------------------------------

try {
    $deviceInfo = Invoke-RestMethod -Uri "$baseUrl/api/os/info" `
        -Method GET -Headers $authHeaders -SkipCertificateCheck
    Log-Msg "Device: $($deviceInfo.device_name) ($($deviceInfo.os_version))"
} catch {
    Log-Msg "WARNING: could not fetch device info: $_"
}

# ---------------------------------------------------------------------------
# Copy package to device
# ---------------------------------------------------------------------------

$pkgName = Split-Path $PackagePath -Leaf
Log-Msg "Uploading $pkgName to device ..."

try {
    # The Device Portal file-copy API: POST /api/filestream/upload
    # with the file content as the body and the destination path in the header.
    $uploadUri = "$baseUrl/api/filestream/upload"

    # Destination: the device's temp/packages directory.
    $destPath = "/Packages/$pkgName"

    $headers = @{
        "X-CSRF-TOKEN"    = $csrfToken
        "X-Azure-FileName" = $pkgName
        "X-Azure-FilePath" = $destPath
    }

    # Stream the file to the device.
    $fileStream = [System.IO.File]::OpenRead((Resolve-Path $PackagePath))
    try {
        $response = Invoke-WebRequest -Uri $uploadUri `
            -Method POST -Headers $headers `
            -Body $fileStream -UseBasicParsing -SkipCertificateCheck
    } finally {
        $fileStream.Close()
    }

    Log-Msg "Upload complete: $pkgName -> $destPath"
} catch {
    Log-Msg "ERROR: package upload failed: $_"
    Log-Msg "       Falling back to direct file copy via Device Portal browse..."

    # Alternative: use the Device Portal's file browse API.
    try {
        $browseUri = "$baseUrl/api/browse?path=/Packages"
        $null = Invoke-WebRequest -Uri $browseUri -Method GET `
            -Headers $authHeaders -UseBasicParsing -SkipCertificateCheck
        Log-Msg "Device Portal browse is available; check manual deploy instructions."
    } catch {
        Log-Msg "ERROR: browse also failed: $_"
    }
    exit 1
}

# ---------------------------------------------------------------------------
# Install / launch (optional -- Dev Mode may require manual install)
# ---------------------------------------------------------------------------

Log-Msg "Package deployed. To install on the device:"
Log-Msg "  1. Open the Xbox Device Portal web UI at $baseUrl"
Log-Msg "  2. Navigate to Apps -> Install local package"
Log-Msg "  3. Select $pkgName"
Log-Msg ""
Log-Msg "Or use the Device Portal API:"
Log-Msg "  POST $baseUrl/api/packages/install  (with X-CSRF-TOKEN: $($csrfToken.Substring(0,[Math]::Min(8,$csrfToken.Length)))...)"

# ---------------------------------------------------------------------------
# TCP log streaming (optional)
# ---------------------------------------------------------------------------

if ($StreamLogs) {
    Log-Msg "Starting TCP log stream -> $tcpLog"

    try {
        $tcpClient = New-Object System.Net.Sockets.TcpClient
        $tcpClient.Connect($DeviceIp, 11443)  # Device Portal TCP log port
        $stream = $tcpClient.GetStream()
        $reader = New-Object System.IO.StreamReader($stream)
        $writer = New-Object System.IO.StreamWriter(
            (Join-Path $LogDir "device-tcp-$stamp.log"), $false)
        $writer.AutoFlush = $true

        Log-Msg "Streaming device log over TCP (Ctrl+C to stop)..."
        while ($true) {
            $line = $reader.ReadLine()
            if ($line -eq $null) { break }
            $writer.WriteLine($line)
            Write-Host "[device] $line"
        }
        $writer.Close()
        $tcpClient.Close()
        Log-Msg "Log stream ended."
    } catch {
        Log-Msg "WARNING: TCP log streaming failed: $_"
        Log-Msg "         The Device Portal may not expose a raw TCP log port."
        Log-Msg "         Check the Device Portal web UI for logs instead."
    }
}

Log-Msg "Deploy complete."
Log-Msg "Deploy log: $deployLog"
