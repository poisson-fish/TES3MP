import argparse
import datetime
import os
import subprocess
import hashlib
from pathlib import Path
import secrets
import shlex

root = Path.cwd().resolve()
timestamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
parser = argparse.ArgumentParser(description="Create a fresh authoritative Seyda Neen town campaign.")
parser.add_argument("--output", type=Path)
parser.add_argument("--config", type=Path, default=root / "build/chargen-seyda-neen-config")
parser.add_argument("--profiles", type=Path, default=root / "build/chargen-startup-01/players.txt")
parser.add_argument("--port", type=int, default=25943)
parser.add_argument("--no-select", action="store_true", help="Prepare a separate campaign without changing the current launcher selection")
parser.add_argument("--starting-clothes", action="store_true", help="Grant and equip a basic stock shirt and pants once at character completion")
parser.add_argument("--starting-gold", type=int, default=0, help="Grant this many stock drakes once at character completion")
parser.add_argument("--fargoth-ring", action="store_true", help="Explicitly admit stock LocalState, ring dialogue and its authored container route in a fresh V98 town")
parser.add_argument("--nuccius", action="store_true", help="Explicitly admit stock voduniusScript and MS_Nuccius dialogue in a fresh V98 town")
parser.add_argument("--lookout-stump", action="store_true",
                    help="Start both characters at the post-lookout stump activation checkpoint in a fresh V98 town")
parser.add_argument("--connection-timeout-ms", type=int, default=60000, help="Allow cold connected-cell resource loading (1,000..120,000 ms)")
parser.add_argument("--spawn", default="-11450:-71000:300", help="Stock town street, outside the tutorial courtyard (X:Y:Z)")
parser.add_argument("--radius", choices=("single", "0", "1", "2", "3", "4", "5", "6", "7"), default="0",
    help="Default binds the town exterior and connected interiors; NPC script interactions require explicit story admission.")
args = parser.parse_args()
if not 1 <= args.port <= 65535: parser.error("port outside 1..65535")
if not 1000 <= args.connection_timeout_ms <= 120000: parser.error("connection timeout outside 1,000..120,000 ms")
if not 0 <= args.starting_gold <= 1000000: parser.error("starting gold outside 0..1,000,000")
out = args.output.resolve() if args.output else root / "build" / f"playtest-seyda-neen-{timestamp}"
out.mkdir(parents=True, exist_ok=False)

source = out / "bootstrap"
binary = root / "build/vnext-product"
environment = os.environ.copy()
environment["PATH"] = os.pathsep.join((str(binary), str(root / "deps/installed/x64-windows/bin"), environment.get("PATH", "")))
with (out / "bootstrap.log").open("wb") as log:
    subprocess.run([str(binary / "tes3mp_native_bootstrap.exe"), str(args.config.resolve()), str(source),
        "exterior:-2:-9", "player", "player", args.radius, args.spawn,
        str(root / "files/settings-default.cfg"), "town"], env=environment, stdout=log, stderr=subprocess.STDOUT, check=True)
for name in ("native.txt", "manifest.txt", "client-content.cfg", "server-content.cfg"):
    (out / name).write_bytes((source / name).read_bytes())
stories = []
acquisitions = ""
container_activation = ""
if args.fargoth_ring or args.lookout_stump:
    # OpenMW resolves winning placements and authored stacks.
    inspected = subprocess.run([str(binary / "tes3mp_native_bootstrap.exe"), "--inspect-containers",
        str(args.config.resolve()), "exterior:-2:-9"], env=environment, capture_output=True, text=True, check=True)
    (out / "containers.log").write_text(inspected.stdout)
    containers = []
    for line in inspected.stdout.splitlines():
        if not line.startswith("container="):
            continue
        fields = [field.split("=", 1) for field in shlex.split(line)]
        containers.append((dict(fields[:3]), [(fields[i][1], fields[i + 1][1])
            for i in range(len(fields) - 1) if fields[i][0] == "item"]))
if args.fargoth_ring:
    sources = [placement for placement, items in containers if ("ring_keley", "1") in items]
    if len(sources) != 1:
        raise ValueError("Expected exactly one authored Seyda Neen ring container")
    stories.append('story 91 scripts 1 script "LocalState" running 1 globals 0 dialogues 2 "ring" "MS_FargothRing"')
    acquisitions = f'acquisitions 1 story 91 container {sources[0]["container"]} item "ring_keley" count 1\n'
if args.nuccius:
    stories.append('story 92 scripts 1 script "voduniusScript" running 1 globals 0 dialogues 2 "vodunius nuccius" "MS_Nuccius"')
if args.lookout_stump:
    stumps = [placement for placement, _ in containers if placement["record"] == "flora_treestump_unique"]
    if len(stumps) != 1:
        raise ValueError("Expected exactly one authored Seyda Neen lookout stump")
    stump = int(stumps[0]["container"])
    stories.append('story 93 scripts 1 script "treestumpScript" running 1 globals 1 "fargothwalk" dialogues 1 "MS_Lookout"')
    container_activation = f"container_activation 93 {stump} 20 2\n"
    with (out / "client-content.cfg").open("a", newline="\n") as client:
        client.write(f"tes3mp-content-interactive-object-map={stump}={stump & 0xffffffff}\n")
if stories:
    native = (out / "native.txt").read_text()
    if not native.startswith("native-runtime-1\n"):
        raise ValueError("Expected canonical native-runtime-1 descriptor")
    native += f'personal_scripts {len(stories)} {" ".join(stories)}\n' + acquisitions + container_activation
    prior = (out / "manifest.txt").read_text().strip()
    manifest = hashlib.sha256((prior + native).encode()).hexdigest()
    for name in ("native.txt", "server-content.cfg", "client-content.cfg"):
        text = native if name == "native.txt" else (out / name).read_text()
        (out / name).write_text(text.replace(prior, manifest), newline="\n")
    (out / "manifest.txt").write_text(manifest + "\n", newline="\n")
starting_items = []
if args.starting_clothes:
    starting_items.extend(('"common_shirt_01" 1 8', '"common_pants_01" 1 9'))
if args.starting_gold:
    starting_items.append(f'"gold_001" {args.starting_gold} -1')
if starting_items:
    with (out / "native.txt").open("a", newline="\n") as descriptor:
        descriptor.write(f'starting_items {len(starting_items)} {" ".join(starting_items)}\n')

port = args.port
server_cfg_content = (
    (out / "server-content.cfg").read_text()
    + f"bind_address=127.0.0.1\nport={port}\ntick_interval_ms=33\ndisconnect_grace_ms=30000\n"
    + "join_password_file=join-password.txt\nplayer_identity_file=players.txt\n"
)
(out / "server.cfg").write_text(server_cfg_content, newline="\n")

password = secrets.token_hex(24)
(out / "join-password.txt").write_text(password + "\n", newline="\n")

manifest = (out / "manifest.txt").read_text().strip()
records = args.profiles.read_text().splitlines()

for index, role in enumerate(("Alice", "Bob")):
    credential = secrets.token_bytes(32)
    (out / f"{role}.credential").write_bytes(credential)
    fields = records[index + 1].split()
    assert fields[5:11] == ["0", "1", "1", "1", "-", "0"]
    fields[2] = next(line.split("=", 1)[1] for line in server_cfg_content.splitlines() if line.startswith("default_appearance_id="))
    fields[3] = manifest
    fields[4] = hashlib.sha256(credential).hexdigest()
    records[index + 1] = " ".join(fields)

    user = out / f"{role}-user"
    user.mkdir()
    user_cfg = (args.config / "openmw.cfg").read_text() + "\n" + (out / "client-content.cfg").read_text()
    (user / "openmw.cfg").write_text(user_cfg, newline="\n")

    settings_cfg = (
        "[Video]\n"
        "resolution x = 1000\n"
        "resolution y = 700\n"
        "window mode = 2\n"
        "window border = true\n"
        "minimize on focus loss = false\n"
        "framerate limit = 60\n"
    )
    (user / "settings.cfg").write_text(settings_cfg, newline="\n")

(out / "players.txt").write_text("\n".join(records) + "\n", newline="\n")

common = (
    "StopScript CharGen\n"
    "set CharGenState to -1\n"
    "EnableInventoryMenu\n"
    "EnableMagicMenu\n"
    "EnableMapMenu\n"
    "EnableStatsMenu\n"
    "EnablePlayerControls\n"
)
(out / "resume.txt").write_text(common, newline="\n")
(out / "Alice-startup.txt").write_text(
    common + "EnableStatReviewMenu\nEnableNameMenu\n",
    newline="\n",
)
(out / "Bob-startup.txt").write_text(
    common + "EnableStatReviewMenu\nEnableNameMenu\n",
    newline="\n",
)

launcher_script = rf'''param([ValidateSet('All','Server','Alice','Bob','Clients')][string]$Target = 'All')
$ErrorActionPreference = 'Stop'
$testRoot = $PSScriptRoot
$repoRoot = Split-Path (Split-Path $testRoot -Parent) -Parent
$productRoot = Join-Path $repoRoot 'build/vnext-product'
$depsRoot = Join-Path $repoRoot 'deps/installed/x64-windows/bin'
$env:PATH = "$productRoot;$depsRoot;$env:PATH"
$env:OSG_LIBRARY_PATH = "$depsRoot\osgPlugins-3.6.5"
$logRoot = Join-Path $repoRoot ('build/logs/' + (Split-Path $testRoot -Leaf))
New-Item -ItemType Directory -Force -Path $logRoot | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$launched = @()

if ($Target -in @('All','Server')) {{
    $existing = Get-NetUDPEndpoint -LocalPort {port} -ErrorAction SilentlyContinue
    if ($existing) {{
        throw 'UDP port {port} is already occupied. Stop the existing test server before restarting.'
    }}
    Write-Host "Starting tes3mp_server on port {port}..."
    $serverBatch = Join-Path $testRoot "run-server.cmd"
    @(
        "@echo off",
        "set `"PATH=$productRoot;$depsRoot;%PATH%`"",
        "set `"OSG_LIBRARY_PATH=$depsRoot\osgPlugins-3.6.5`"",
        "cd /d `"$productRoot`"",
        "`"$productRoot\tes3mp_server.exe`" `"$testRoot\server.cfg`" > `"$logRoot\server-$stamp.stdout.log`" 2> `"$logRoot\server-$stamp.stderr.log`""
    ) | Set-Content -Path $serverBatch -Encoding Ascii
    $res = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{{
        CommandLine = "cmd.exe /c `"$serverBatch`""
        CurrentDirectory = $productRoot
    }}
    if ($res.ReturnValue -ne 0) {{
        throw "Failed to start tes3mp_server (WMI return code $($res.ReturnValue))"
    }}

    $deadline = (Get-Date).AddSeconds(90)
    $ready = $null
    do {{
        Start-Sleep -Milliseconds 500
        $ready = Get-NetUDPEndpoint -LocalPort {port} -ErrorAction SilentlyContinue
    }} while (-not $ready -and (Get-Date) -lt $deadline)
    if (-not $ready) {{
        throw ('Test server has not opened port {port} within 90 seconds. Inspect server logs in: ' + $logRoot)
    }}
    $serverProc = Get-CimInstance Win32_Process -Filter "Name = 'tes3mp_server.exe'" | Where-Object {{ $_.CommandLine -like "*$testRoot*" }}
    $actualServerPid = if ($serverProc) {{ $serverProc.ProcessId }} else {{ $res.ProcessId }}
    Write-Host "Server is ready on port {port} (Server PID $actualServerPid)."
    $launched += @{{ role='Server'; pid=$actualServerPid }}
}}

if ($Target -ne 'Server') {{
    $roles = if ($Target -in @('All','Clients')) {{ @('Alice','Bob') }} else {{ @($Target) }}
    foreach ($role in $roles) {{
        $existing = Get-CimInstance Win32_Process -Filter "Name = 'openmw.exe'" | Where-Object {{ $_.CommandLine -like ('*' + $testRoot + '/' + $role + '.credential*') -or $_.CommandLine -like ('*' + $testRoot + '\' + $role + '.credential*') }}
        if ($existing) {{
            throw "$role is already running. Close that client before reconnecting."
        }}
        $userRoot = Join-Path $testRoot ($role + '-user')
        $playerNumber = if ($role -eq 'Alice') {{ '1' }} else {{ '2' }}
        $registration = Get-Content (Join-Path $testRoot 'players.txt') | Where-Object {{ $_ -match ('^' + $playerNumber + ' ') }} | Select-Object -First 1
        $roleStartup = Join-Path $testRoot "$role-startup.txt"
        $startupFile = if (($registration -split ' ')[5] -eq '1') {{
            Join-Path $testRoot 'resume.txt'
        }} elseif (Test-Path $roleStartup) {{
            $roleStartup
        }} else {{
            Join-Path $testRoot 'startup.txt'
        }}
        $clientArgs = @(
            "--tes3mp-enable=1",
            "--tes3mp-host=127.0.0.1",
            "--tes3mp-port={port}",
            "--tes3mp-timeout-ms={args.connection_timeout_ms}",
            "--tes3mp-password-file=`"$testRoot\join-password.txt`"",
            "--tes3mp-player-credential-file=`"$testRoot\$role.credential`"",
            "--config=`"$userRoot`"",
            "--replace=config",
            "--user-data=`"$userRoot`"",
            "--resources=`"$productRoot\resources`"",
            "--start=`"Seyda Neen`"",
            "--skip-menu=1",
            "--new-game=0",
            "--no-grab=1",
            "--script-console=1",
            "--script-run=`"$startupFile`""
        ) -join ' '
        $clientBatch = Join-Path $testRoot "run-$role.cmd"
        @(
            "@echo off",
            "set `"PATH=$productRoot;$depsRoot;%PATH%`"",
            "set `"OSG_LIBRARY_PATH=$depsRoot\osgPlugins-3.6.5`"",
            "cd /d `"$productRoot`"",
            "`"$productRoot\openmw.exe`" $clientArgs > `"$logRoot\$role-$stamp.stdout.log`" 2> `"$logRoot\$role-$stamp.stderr.log`""
        ) | Set-Content -Path $clientBatch -Encoding Ascii
        Write-Host "Launching client $role..."
        $res = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{{
            CommandLine = "cmd.exe /c `"$clientBatch`""
            CurrentDirectory = $productRoot
        }}
        if ($res.ReturnValue -ne 0) {{
            throw "Failed to start $role client (WMI return code $($res.ReturnValue))"
        }}
        Start-Sleep -Seconds 2
        $clientProc = Get-CimInstance Win32_Process -Filter "Name = 'openmw.exe'" | Where-Object {{ $_.CommandLine -like "*$role.credential*" }}
        $actualPid = if ($clientProc) {{ $clientProc.ProcessId }} else {{ $res.ProcessId }}
        $launched += @{{ role=$role; pid=$actualPid }}
    }}
}}

$launched | ConvertTo-Json | Set-Content (Join-Path $testRoot "processes-$stamp.json")
$launched | ForEach-Object {{ Write-Output ($_.role + ' PID ' + $_.pid) }}
Write-Output ('Session directory: ' + $testRoot)
Write-Output ('Logs directory: ' + $logRoot)
'''

(out / "launch.ps1").write_text(launcher_script, newline="\n")
if not args.no_select:
    (root / "build/manual-chargen-current.txt").write_text(str(out), newline="\n")
print(f"Prepared fresh Seyda Neen playtest environment at: {out}")
