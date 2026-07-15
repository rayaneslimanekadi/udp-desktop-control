param(
    [string]$Name = "udp-computer-use",
    [string]$AgentHost = "127.0.0.1",
    [ValidateRange(1, 65535)]
    [int]$Port = 47992,
    [string]$Token = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

foreach ($command in @("cmake", "codex")) {
    if (-not (Get-Command $command -ErrorAction SilentlyContinue)) {
        throw "'$command' was not found on PATH."
    }
}

$python = $null
if (Get-Command py -ErrorAction SilentlyContinue) {
    $python = (& py -3 -c "import sys; assert sys.version_info >= (3, 11); print(sys.executable)" 2>$null | Select-Object -Last 1)
}
if (-not $python -and (Get-Command python -ErrorAction SilentlyContinue)) {
    $python = (& python -c "import sys; assert sys.version_info >= (3, 11); print(sys.executable)" | Select-Object -Last 1)
}
if (-not $python) { throw "Python 3.11 or newer was not found." }

Push-Location $root
try {
    & cmake -S . -B build
    if ($LASTEXITCODE -ne 0) { throw "CMake configuration failed." }
    & cmake --build build --config Release
    if ($LASTEXITCODE -ne 0) { throw "Release build failed." }
} finally {
    Pop-Location
}

$pythonPath = Join-Path $root "python"
$arguments = @(
    "mcp", "add", $Name,
    "--env", "PYTHONPATH=$pythonPath",
    "--env", "UDP_CU_HOST=$AgentHost",
    "--env", "UDP_CU_PORT=$Port"
)
if ($Token) { $arguments += @("--env", "UDP_CU_TOKEN=$Token") }
$arguments += @("--", $python, "-m", "udp_computer_use.mcp_server")

& codex @arguments
if ($LASTEXITCODE -ne 0) {
    throw "Registration failed. If '$Name' already exists, run: codex mcp remove $Name"
}

$agent = Join-Path $root "build\Release\udp-desktop-agent.exe"
$agentCommand = "& `"$agent`" --host $AgentHost --port $Port"
if ($Token) { $agentCommand += " --token `"$Token`"" }
Write-Host "Registered '$Name' with Codex."
Write-Host "Start the agent with: $agentCommand"
Write-Host "Then restart Codex and run /mcp to verify the connection."
