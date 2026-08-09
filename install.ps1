#Requires -Version 5.1
<#
.SYNOPSIS
  Cardputer-ADV 耳语听写键盘 · 服务端依赖安装

.DESCRIPTION
  - 分步进度条 / 状态提示
  - 可选国内 PyPI 与 Hugging Face 镜像
  - 写入 install_config.bat 供 run.bat 复用
  - 安装 pip 版 CUDA 12 运行库（非完整 Toolkit）
#>

[CmdletBinding()]
param(
    # 非交互：1=清华 2=阿里 3=中科大 4=腾讯 5=华为 6=官方 0=默认；留空则交互选择
    [ValidateSet('','0','1','2','3','4','5','6')]
    [string]$PyPiMirror = '',

    # 非交互：1=hf-mirror 2=官方 0=不设置；留空则交互选择
    [ValidateSet('','0','1','2')]
    [string]$HfMirror = '',

    # 跳过 GPU 运行库
    [switch]$SkipGpu
)

$ErrorActionPreference = 'Stop'
$Root = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
Set-Location -LiteralPath $Root

$TotalSteps = 6
$Script:Step = 0
$ConfigFile = Join-Path $Root 'install_config.bat'
$ErrorLog = Join-Path $env:TEMP 'wvk_install_err.log'
$UseGpuLibs = $false

$PyPiCatalog = [ordered]@{
    '1' = @{ Name = '清华 TUNA'; Url = 'https://pypi.tuna.tsinghua.edu.cn/simple'; Host = 'pypi.tuna.tsinghua.edu.cn' }
    '2' = @{ Name = '阿里云';     Url = 'https://mirrors.aliyun.com/pypi/simple';          Host = 'mirrors.aliyun.com' }
    '3' = @{ Name = '中科大 USTC'; Url = 'https://pypi.mirrors.ustc.edu.cn/simple';      Host = 'pypi.mirrors.ustc.edu.cn' }
    '4' = @{ Name = '腾讯云';     Url = 'https://mirrors.cloud.tencent.com/pypi/simple'; Host = 'mirrors.cloud.tencent.com' }
    '5' = @{ Name = '华为云';     Url = 'https://mirrors.huaweicloud.com/repository/pypi/simple'; Host = 'mirrors.huaweicloud.com' }
    '6' = @{ Name = '官方 PyPI';  Url = 'https://pypi.org/simple';                       Host = 'pypi.org' }
    '0' = @{ Name = 'pip 默认';   Url = ''; Host = '' }
}

function Write-Banner {
    Write-Host ''
    Write-Host '================================================================' -ForegroundColor Cyan
    Write-Host '  Cardputer-ADV 耳语听写键盘 · 服务端依赖安装' -ForegroundColor Cyan
    Write-Host '----------------------------------------------------------------'
    Write-Host '  需要: Python 3.10 ~ 3.12  (安装时勾选 Add python.exe to PATH)'
    Write-Host '  说明: 安装 pip CUDA 运行库，不必单独装完整 CUDA Toolkit'
    Write-Host '================================================================' -ForegroundColor Cyan
    Write-Host ''
}

function Show-ProgressBar {
    param([int]$Current, [int]$Total, [string]$Label)
    $pct = [math]::Max(0, [math]::Min(100, [int](100 * $Current / $Total)))
    $filled = [int](30 * $pct / 100)
    $bar = ('#' * $filled) + ('-' * (30 - $filled))
    Write-Host ("  总进度 [{0}] {1,3}%  {2}" -f $bar, $pct, $Label) -ForegroundColor DarkCyan
}

function Start-Step {
    param([string]$Name)
    $Script:Step++
    Write-Host ''
    Write-Host '----------------------------------------------------------------' -ForegroundColor DarkGray
    Show-ProgressBar -Current $Script:Step -Total $TotalSteps -Label ''
    Write-Host ("  [步骤 {0}/{1}] {2}" -f $Script:Step, $TotalSteps, $Name) -ForegroundColor Yellow
    Write-Host '----------------------------------------------------------------' -ForegroundColor DarkGray
}

function Write-Ok   { param([string]$m) Write-Host "  [完成] $m" -ForegroundColor Green }
function Write-Info { param([string]$m) Write-Host "  [信息] $m" -ForegroundColor Gray }
function Write-Warn { param([string]$m) Write-Host "  [警告] $m" -ForegroundColor DarkYellow }
function Write-Err  { param([string]$m) Write-Host "  [错误] $m" -ForegroundColor Red }

function Invoke-Native {
    param([string]$File, [string[]]$ArgList, [string]$Activity = '运行中')
    # 实时输出，并在控制台显示活动状态
    Write-Progress -Activity $Activity -Status ($ArgList -join ' ') -PercentComplete -1
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $File
    $psi.Arguments = ($ArgList | ForEach-Object {
        if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ }
    }) -join ' '
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    $psi.WorkingDirectory = $Root
    # 继承当前环境（含 venv PATH）
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    $null = $p.Start()
    $stdout = $p.StandardOutput.ReadToEnd()
    $stderr = $p.StandardError.ReadToEnd()
    $p.WaitForExit()
    Write-Progress -Activity $Activity -Completed
    if ($stdout) { Write-Host $stdout }
    if ($stderr) { Write-Host $stderr -ForegroundColor DarkGray }
    return $p.ExitCode
}

function Get-PythonCmd {
    $cmd = Get-Command python -ErrorAction SilentlyContinue
    if (-not $cmd) { return $null }
    return $cmd.Source
}

function Test-PythonVersion {
    param([string]$PythonExe)
    $verText = & $PythonExe --version 2>&1 | Out-String
    $verText = $verText.Trim()
    Write-Info $verText
    $code = @'
import sys
v = sys.version_info
raise SystemExit(0 if v.major == 3 and 10 <= v.minor <= 12 else 1)
'@
    & $PythonExe -c $code
    if ($LASTEXITCODE -ne 0) {
        throw "需要 Python 3.10~3.12，当前: $verText"
    }
    & $PythonExe -c 'import venv, ensurepip'
    if ($LASTEXITCODE -ne 0) {
        throw '缺少 venv/ensurepip，请重装官方 Python 并勾选 pip'
    }
    $exe = & $PythonExe -c 'import sys; print(sys.executable)'
    Write-Info "解释器: $exe"
    return $exe
}

function Get-FreeGb {
    try {
        $drive = (Get-Item -LiteralPath $Root).PSDrive.Name
        $free = (Get-PSDrive -Name $drive).Free
        return [math]::Round($free / 1GB, 1)
    } catch { return $null }
}

function Select-Mirrors {
    if (-not $PyPiMirror) {
        Write-Host ''
        Write-Host '  请选择 PyPI 软件源 (装 Python 包):' -ForegroundColor White
        Write-Host '    [1] 清华 TUNA     https://pypi.tuna.tsinghua.edu.cn/simple'
        Write-Host '    [2] 阿里云         https://mirrors.aliyun.com/pypi/simple'
        Write-Host '    [3] 中科大 USTC    https://pypi.mirrors.ustc.edu.cn/simple'
        Write-Host '    [4] 腾讯云         https://mirrors.cloud.tencent.com/pypi/simple'
        Write-Host '    [5] 华为云         https://mirrors.huaweicloud.com/repository/pypi/simple'
        Write-Host '    [6] 官方 PyPI      https://pypi.org/simple  (海外/已有代理)'
        Write-Host '    [0] 跳过镜像，使用 pip 默认配置'
        Write-Host ''
        $input = Read-Host '  输入序号 [默认 1 清华]'
        if ([string]::IsNullOrWhiteSpace($input)) { $input = '1' }
        $PyPiMirror = $input.Trim()
    }
    if (-not $PyPiCatalog.Contains($PyPiMirror)) {
        Write-Warn '无效选项，回退到清华 TUNA'
        $PyPiMirror = '1'
    }
    $pypi = $PyPiCatalog[$PyPiMirror]

    if (-not $HfMirror) {
        Write-Host ''
        Write-Host '  首次运行会从 Hugging Face 下载 large-v3 模型 (约 3GB)。' -ForegroundColor White
        Write-Host '  请选择模型下载加速方式:'
        Write-Host '    [1] hf-mirror.com 国内镜像  (推荐国内直连)'
        Write-Host '    [2] 官方 huggingface.co     (海外/已有代理)'
        Write-Host '    [0] 不设置 (沿用系统环境变量)'
        Write-Host ''
        $input = Read-Host '  输入序号 [默认 1 hf-mirror]'
        if ([string]::IsNullOrWhiteSpace($input)) { $input = '1' }
        $HfMirror = $input.Trim()
    }

    $hfUrl = ''
    $hfName = '不修改'
    switch ($HfMirror) {
        '1' { $hfUrl = 'https://hf-mirror.com'; $hfName = 'hf-mirror.com' }
        '2' { $hfUrl = 'https://huggingface.co'; $hfName = '官方 Hugging Face' }
        default { $hfUrl = ''; $hfName = '不修改' }
    }

    return [pscustomobject]@{
        PyPiName = $pypi.Name
        PyPiUrl  = $pypi.Url
        PyPiHost = $pypi.Host
        HfUrl    = $hfUrl
        HfName   = $hfName
    }
}

function Save-Config {
    param($M)
    $lines = @(
        '@echo off'
        'REM Auto-generated by install.ps1 - sourced by run.bat'
        ('set "WVK_PYPI_URL={0}"' -f $M.PyPiUrl)
        ('set "WVK_PYPI_HOST={0}"' -f $M.PyPiHost)
        ('set "WVK_HF_ENDPOINT={0}"' -f $M.HfUrl)
        ('set "WVK_MIRROR_NAME={0}"' -f $M.PyPiName)
        ('set "WVK_HF_NAME={0}"' -f $M.HfName)
        'if defined WVK_HF_ENDPOINT set "HF_ENDPOINT=%WVK_HF_ENDPOINT%"'
    )
    # install_config.bat 用系统默认 ANSI，避免 cmd 读乱码
    $gbk = [System.Text.Encoding]::GetEncoding(936)
    [System.IO.File]::WriteAllLines($ConfigFile, $lines, $gbk)
    Write-Info "已写入 $ConfigFile"
}

function Invoke-PipInstall {
    param(
        [string]$VenvPython,
        [string[]]$Packages,
        [string]$PyPiUrl,
        [string]$PyPiHost,
        [string]$Activity
    )
    $args = @('-m', 'pip', 'install', '--progress-bar', 'on', '--disable-pip-version-check')
    if ($PyPiUrl) {
        $args += @('-i', $PyPiUrl, '--trusted-host', $PyPiHost)
        Write-Info "pip 源: $PyPiUrl"
    }
    $args += $Packages
    Write-Info ("执行: {0} {1}" -f $VenvPython, ($args -join ' '))
    Write-Host ''

    # 直接前台调用，保留 pip 自带进度条
    $oldEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    & $VenvPython @args
    $code = $LASTEXITCODE
    $ErrorActionPreference = $oldEap
    Write-Host ''
    if ($code -ne 0) {
        $msg = "[{0}] pip failed exit={1} packages={2}" -f (Get-Date), $code, ($Packages -join ' ')
        Add-Content -LiteralPath $ErrorLog -Value $msg -ErrorAction SilentlyContinue
        throw "pip 安装失败 (exit=$code)。可换镜像后重试。"
    }
}

# ============================ main ============================
try {
    if (Test-Path -LiteralPath $ErrorLog) { Remove-Item -LiteralPath $ErrorLog -Force -ErrorAction SilentlyContinue }

    Write-Banner

    # Step 1
    Start-Step '环境检查 (Python / 磁盘)'
    $py = Get-PythonCmd
    if (-not $py) { throw '找不到 python。请安装 Python 3.10~3.12 并勾选 Add to PATH。' }
    $null = Test-PythonVersion -PythonExe $py
    $free = Get-FreeGb
    if ($null -ne $free) {
        Write-Info ("当前盘剩余约 {0} GB (模型+依赖建议预留 >= 6 GB)" -f $free)
        if ($free -lt 4) { Write-Warn '磁盘空间偏紧，下载 large-v3 时可能失败。' }
    }
    Write-Ok 'Python 与环境检查通过'

    # Step 2
    Start-Step '选择软件源 (PyPI + 模型镜像)'
    $mirrors = Select-Mirrors
    Save-Config -M $mirrors
    Write-Info ("PyPI : {0}" -f $mirrors.PyPiName)
    if ($mirrors.PyPiUrl) { Write-Info ("地址 : {0}" -f $mirrors.PyPiUrl) }
    Write-Info ("模型 : {0}" -f $mirrors.HfName)
    if ($mirrors.HfUrl) { Write-Info ("HF   : {0}" -f $mirrors.HfUrl) }
    Write-Ok '镜像已选定并写入 install_config.bat'

    # Step 3
    Start-Step '创建 / 复用虚拟环境 .venv'
    $venvPy = Join-Path $Root '.venv\Scripts\python.exe'
    if (Test-Path -LiteralPath $venvPy) {
        Write-Info '已存在 .venv，直接复用'
    } else {
        Write-Info '正在创建 .venv ...'
        Write-Progress -Activity '创建虚拟环境' -Status '.venv' -PercentComplete 30
        & $py -m venv (Join-Path $Root '.venv')
        Write-Progress -Activity '创建虚拟环境' -Completed
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $venvPy)) {
            throw '创建虚拟环境失败'
        }
    }
    Write-Info "venv Python: $venvPy"
    Write-Ok '虚拟环境就绪'

    # Step 4
    Start-Step '升级 pip / setuptools / wheel'
    Invoke-PipInstall -VenvPython $venvPy -Packages @('--upgrade', 'pip', 'setuptools', 'wheel') `
        -PyPiUrl $mirrors.PyPiUrl -PyPiHost $mirrors.PyPiHost -Activity '升级 pip'
    $pipVer = & $venvPy -m pip --version
    Write-Info $pipVer
    Write-Ok '打包工具已升级'

    # Step 5
    Start-Step '安装核心依赖 faster-whisper + numpy'
    Write-Info '体积较大，请耐心等待；下方为 pip 进度条'
    Invoke-PipInstall -VenvPython $venvPy -Packages @('faster-whisper>=1.0.3', 'numpy>=1.24') `
        -PyPiUrl $mirrors.PyPiUrl -PyPiHost $mirrors.PyPiHost -Activity '安装核心依赖'
    try {
        $check = & $venvPy -c "import faster_whisper, numpy; print('faster-whisper', getattr(faster_whisper,'__version__','?'), '| numpy', numpy.__version__)"
        Write-Ok "import 自检通过: $check"
    } catch {
        Write-Warn '包已安装但 import 自检失败，运行时再观察'
    }
    Write-Ok '核心依赖安装完成'

    # Step 6
    Start-Step '检测 GPU 并安装 CUDA 12 运行库'
    $hasNvidia = $false
    if (-not $SkipGpu) {
        $smi = Get-Command nvidia-smi -ErrorAction SilentlyContinue
        if ($smi) {
            & nvidia-smi | Out-Null
            if ($LASTEXITCODE -eq 0) { $hasNvidia = $true }
        }
    }

    if (-not $hasNvidia) {
        if ($SkipGpu) { Write-Info '已指定 -SkipGpu，跳过 GPU 运行库' }
        else { Write-Warn '未检测到可用的 NVIDIA GPU / nvidia-smi' }
        Write-Info '建议 run.bat 使用: --model medium --device cpu --compute-type int8'
    } else {
        Write-Ok '检测到 NVIDIA GPU'
        try {
            $gpuLine = & nvidia-smi --query-gpu=name,memory.total --format=csv,noheader 2>$null
            if ($gpuLine) { Write-Info "GPU: $gpuLine" }
        } catch {}
        Write-Info '安装 CUDA 12 运行库: nvidia-cublas-cu12 + nvidia-cudnn-cu12'
        Write-Info '这是 pip 包，不是完整 CUDA Toolkit；驱动已支持即可'
        try {
            Invoke-PipInstall -VenvPython $venvPy -Packages @('nvidia-cublas-cu12', 'nvidia-cudnn-cu12') `
                -PyPiUrl $mirrors.PyPiUrl -PyPiHost $mirrors.PyPiHost -Activity '安装 GPU 运行库'
            $UseGpuLibs = $true
            & $venvPy -c "import importlib.util; print('cublas', bool(importlib.util.find_spec('nvidia.cublas'))); print('cudnn', bool(importlib.util.find_spec('nvidia.cudnn')))"
            Write-Ok 'GPU 运行库已安装'
            Write-Info 'run.bat 建议: --model large-v3 --compute-type float16 (可选 --ensemble)'
        } catch {
            Write-Warn "GPU 运行库安装失败: $($_.Exception.Message)"
            Write-Info '仍可尝试 CPU 模式: --model medium --device cpu --compute-type int8'
        }
    }
    Write-Ok 'GPU / CPU 路径配置完成'

    # Done
    Write-Host ''
    Write-Host '================================================================' -ForegroundColor Green
    Write-Host '  安装完成' -ForegroundColor Green
    Write-Host '----------------------------------------------------------------'
    Show-ProgressBar -Current $TotalSteps -Total $TotalSteps -Label '全部完成'
    Write-Host ''
    Write-Host ("  PyPI 镜像 : {0}" -f $mirrors.PyPiName)
    Write-Host ("  模型镜像  : {0}" -f $mirrors.HfName)
    if ($mirrors.HfUrl) { Write-Host ("  HF_ENDPOINT= {0}" -f $mirrors.HfUrl) }
    if ($UseGpuLibs) {
        Write-Host '  计算设备  : NVIDIA GPU 运行库已就绪' -ForegroundColor Green
    } else {
        Write-Host '  计算设备  : CPU / 或 GPU 库未装全' -ForegroundColor DarkYellow
    }
    Write-Host ''
    Write-Host '  下一步:'
    Write-Host '    1. 确认同目录有 whisper_kbd_server.py'
    Write-Host '    2. 运行 run.bat 启动服务'
    Write-Host '    3. 首次会下载 large-v3 (约 3GB)，请保持网络畅通'
    Write-Host ''
    Write-Host "  模型缓存: $env:USERPROFILE\.cache\huggingface"
    Write-Host "  配置文件: $ConfigFile"
    Write-Host ''
    Write-Host '  换源重装: 删除 .venv 后重新运行 install.bat'
    Write-Host '  非交互示例:'
    Write-Host '    powershell -ExecutionPolicy Bypass -File install.ps1 -PyPiMirror 1 -HfMirror 1'
    Write-Host '================================================================' -ForegroundColor Green
    Write-Host ''
    exit 0
}
catch {
    Write-Host ''
    Write-Err $_.Exception.Message
    if (Test-Path -LiteralPath $ErrorLog) {
        Write-Host "  错误日志: $ErrorLog" -ForegroundColor DarkGray
    }
    Write-Host ''
    exit 1
}
finally {
    Write-Progress -Activity 'done' -Completed -ErrorAction SilentlyContinue
}
