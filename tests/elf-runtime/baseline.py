#!/usr/bin/env python3
"""Collect platform test results and refresh their Markdown statistics."""

import argparse
from collections import Counter
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import tempfile


PLATFORMS = {
    'linux-native-x86_64': 'Linux x86-64 对照',
    'linux-native-aarch64': 'Linux ARM64 对照',
    'linux-worker-x86_64': 'Linux x86-64 worker',
    'linux-worker-aarch64': 'Linux ARM64 worker',
    'macos-arm64': 'macOS ARM64',
    'macos-rosetta': 'macOS Rosetta amd64',
    'windows-crossover': 'Windows x64 · CrossOver',
    'windows-x64': 'Windows x64 · AppContainer',
    'windows-arm64': 'Windows ARM64 · AppContainer',
    'wasm-node-x86_64': 'WebAssembly x86-64 · Node',
}

CAPABILITIES = {
    'loader.static-pie': '静态 ELF',
    'loader.musl': '动态链接',
    'loader.vdso': 'vDSO 时钟',
    'clock.sleep': '睡眠时限与信号中断',
    'memory.red-zone-x86-64': 'x86-64 红区',
    'memory.mmap-noreplace': '固定地址映射冲突与错误码',
    'rewrite.generated-code': '生成代码与内存权限',
    'rewrite.elf-jit-readback-aarch64': 'ARM64 JIT · I/O 精确回填',
    'rewrite.x86-compat-mutable-code': 'x86 兼容模式的代码改写',
    'thread.pthread-tls-join': '线程与 TLS',
    'thread.x86-compat-atomics': 'x86 兼容模式共享原子操作',
    'proc.thread-times': '运行中线程的 procfs CPU 时间',
    'signal.targeted-handler': '定向信号',
    'signal.cross-process-thread': '跨进程线程信号',
    'wine.cmd': 'Wine cmd.exe 冷启动',
    'wine.eventlog': 'Wine EventLog 冷启动',
    'wine.defaultinstall': 'Wine DefaultInstall 冷启动分段',
    'wine.wow64': 'Wine WoW64 PE32',
    'wine.wow64-gui': 'Wine WoW64 Wayland 窗口',
    'wine.wow64-unicode': 'Wine WoW64 Unicode 文件名',
    'core.fd-table': '文件描述符表',
    'core.seccomp-bpf': 'Guest seccomp-BPF',
    'core.memfd-reopen': 'memfd 重开与共享',
    'fs.directory-cookies': '目录读取与位置恢复',
    'fd.epoll-eventfd': 'eventfd 与 epoll',
    'fd.timerfd-one-shot': 'timerfd 单次到期与查询',
    'fd.timerfd-periodic': 'timerfd 周期到期与查询',
    'clock.nanosleep': '相对睡眠与信号中断',
    'clock.nanosleep-absolute': '绝对时钟睡眠与信号中断',
    'clock.itimer-real': '进程定时器与 SIGALRM',
    'fd.pipe-wake': '管道与 epoll 唤醒',
    'fd.pipe-signal': '阻塞管道的信号中断与重启',
    'fd.pipe-async': '管道 O_ASYNC 信号与共享打开描述',
    'fd.pipe-async-close': '管道最后对端关闭与异步通知',
    'fd.pipe-async-siginfo': '管道异步通知的 siginfo 编码',
    'fd.posix-lock-close': '关闭 FD 时释放 POSIX 记录锁',
    'fd.posix-lock-vfork-close': 'vfork 子进程关闭宿主文件 FD 时保留父进程的锁',
    'fd.posix-lock-vfork-owner': 'vfork 子进程的宿主文件 POSIX 锁属主与回收',
    'fd.posix-lock-vfork-exec': 'vfork 子进程跨 exec 的宿主文件 POSIX 锁',
    'fd.posix-lock-vfork-exec-cloexec': 'vfork 子进程 exec 关闭别名时仅释放自己的 POSIX 锁',
    'fd.posix-lock-vfork-exec-tmpfs': 'vfork 子进程跨 exec 的 tmpfs POSIX 锁',
    'fd.posix-lock-host-peer': 'Linux 宿主进程和 guest 的文件锁互斥',
    'fd.posix-lock-deadlock': 'tmpfs 阻塞 POSIX 记录锁检测循环等待',
    'fd.posix-lock-interrupt': 'tmpfs 阻塞 POSIX 记录锁的信号中断与重启',
    'fd.posix-lock-range': 'tmpfs POSIX 记录锁的最大偏移和范围运算',
    'fd.posix-lock-opath': 'O_PATH 的锁操作与关闭语义',
    'fd.fcntl-opath': 'O_PATH 的 fcntl 操作与 FD 标志',
    'fd.opath-ioctl-getdents': 'O_PATH 下 ioctl、目录枚举和相对路径查找',
    'fd.posix-lock-query': '记录锁查询的原字段和冲突属主',
    'fd.pipe-record-locks': '匿名管道的 POSIX 与 OFD 记录锁',
    'fd.fifo-record-locks': 'tmpfs FIFO 的 POSIX 与 OFD 记录锁',
    'fd.unix-record-locks': 'AF_UNIX socket 的 POSIX 与 OFD 记录锁',
    'fd.tmpfs-dir-record-locks': 'tmpfs 目录记录锁和共享目录位置',
    'net.tcp-http': 'TCP 回环',
    'net.tcp-recvmmsg': 'TCP 消息向量、短读与半关闭',
    'net.sendmmsg': '套接字批量发送、部分返回与描述符交付',
    'net.inet-socket-timeout': 'TCP 与 UDP 套接字超时和信号中断',
    'net.unix-socket-timeout': 'AF_UNIX 套接字超时和信号中断',
    'net.socket-low-water': 'AF_UNIX 与 UDP 接收低水位和就绪',
    'net.tcp-low-water': 'TCP 接收低水位、阻塞读取和跨进程 epoll 就绪',
    'net.tcp-low-water-local': 'TCP 接收低水位与本地 poll、epoll 就绪',
    'net.socket-identity': '套接字地址族、协议及跨进程描述继承',
    'net.socket-linger': '套接字 SO_LINGER 与最后一次 TCP 关闭',
    'net.tcp-queued-bytes': 'TCP FIONREAD 队列长度、描述别名与半关闭',
    'net.tcp-reset-error': 'TCP 复位错误只报告一次，收到 FIN 后保留 EOF',
    'net.tcp-reset-buffered': 'TCP 复位保留已入队数据并通知跨进程 epoll',
    'net.tcp-inq': 'TCP_INQ 接收队列控制消息、窥读与 FIN',
    'net.tcp-trunc': 'TCP MSG_TRUNC 丢弃读取、窥读与控制消息',
    'net.tcp-trunc-large': 'TCP MSG_TRUNC 大块读取、窥读与 WAITALL 短读',
    'net.tcp-receive-large': 'TCP 大块接收、分散拷贝与等待期间的内存保护变更',
    'net.tcp-read-large': 'TCP read 和 readv 大块读取、向量地址校验与共享非阻塞状态',
    'net.tcp-connect-state': 'TCP 异步连接成功仅返回一次，零长度接收保留就绪语义',
    'net.tcp-connect-refusal': 'TCP 非阻塞连接拒绝、poll 和 epoll 就绪、错误只读取一次',
    'net.tcp-bind-lifecycle': 'TCP 跨进程观察端口保留、最后关闭后重绑并监听',
    'net.tcp-refused-bind-release': '单进程持有时 TCP 连接拒绝后的端口释放、地址、别名和选项',
    'net.tcp-inherited-bind-release': '跨进程继承的 TCP 描述在连接拒绝后释放端口并重新连接',
    'net.tcp-inherited-listener': 'fork 后绑定和监听的 TCP 描述跨进程共享连接与 epoll 就绪',
    'net.tcp-inherited-death': '最后一个继承者退出后立即释放 TCP 端口',
    'net.tcp-inherited-kill': '最后一个继承者被 SIGKILL 终止后立即释放 TCP 端口',
    'net.tcp-refusal-disconnect': 'TCP AF_UNSPEC 取消失败连接、保留未读错误并允许重连',
    'net.tcp-timestamp': 'TCP 接收到达时间戳与 TCP_INQ 控制消息顺序',
    'net.udp-timestamp': 'UDP 到达时间戳、窥读与 SIOCGSTAMP 历史',
    'net.udp-queued-datagram': 'UDP FIONREAD 的首报文长度与空报文就绪',
    'net.udp-shutdown': 'UDP 关闭方向、排队报文与跨进程唤醒',
    'net.udp-destination': 'UDP 目的地址校验、自动绑定与连接错误共享',
    'net.udp-error-ready': 'UDP 异步错误就绪、跨进程通知与单次读取',
    'net.udp-error-queued': 'UDP 错误与发送方关闭后仍在队列中的空报文',
    'net.udp-queued-peer': 'UDP 报文来源、连接变更与端口复用后的队列生命周期',
    'net.udp-rcvbuf': 'UDP 接收缓冲下限、跨进程设置和满队列丢包',
    'net.udp-rcvbuf-maximum': 'UDP 最小接收缓冲的空队列接收最大 IPv4 报文',
    'net.udp': 'UDP 回环',
    'net.udp-recvmmsg': 'UDP 批量接收、报文截断与跨进程待处理错误',
    'net.unix-address-types': 'AF_UNIX 抽象地址按类型隔离与路径地址查找',
    'net.unix-cmsg-truncation': 'AF_UNIX 凭证截断、对齐与文件描述符回收',
    'net.unix-passcred-capture': 'AF_UNIX 凭证入队时机与流读取边界',
    'net.unix-empty-rights': 'AF_UNIX 空 SCM_RIGHTS 与相邻描述符记录',
    'net.unix-peercred': 'AF_UNIX 对端凭证的未设置与连接状态',
    'net.unix-zero-recv': 'AF_UNIX 零长度接收的描述符交付与回收',
    'net.unix-queue-ioctl': 'AF_UNIX 收发队列计数与对端关闭回收',
    'net.unix-procfd-open': 'AF_UNIX procfd 重开、路径标识与端点生命周期',
    'net.unix-recvmmsg': 'AF_UNIX 批量接收、待处理错误与描述符交付',
    'net.dns-cache': '实例 DNS 缓存',
    'process.fork-exec': 'fork / exec',
    'process.ptrace-tasks': 'ptrace 跨进程与线程',
    'process.ptrace-syscalls': 'ptrace 系统调用与任务事件',
    'process.strace-follow': '原装 strace -f',
    'process.vfork-exec': 'vfork exec 保持 PID 和 cwd、分离 CLOEXEC 并交付退出状态',
    'process.vfork-exec-autoreap': 'vfork exec 在 SA_NOCLDWAIT 下交付 SIGCHLD 并自动回收',
    'process.fork-sigchld-policy': 'fork 自动回收时区分 SA_NOCLDWAIT、SIG_IGN 和显式发信号',
    'process.clone3-abi': 'clone3 版本化参数、父子 TID 写入与非法参数',
    'process.clone-tls-x86-64': 'x86-64 clone 和 clone3 在创建任务前拒绝非法 TLS 地址',
    'process.clone3-clear-sighand': 'clone3 清除子进程信号处理器，保留 SIG_IGN、线程掩码和备用栈',
    'process.clone-namespace-permission': 'clone 和 clone3 在创建子进程前检查命名空间权限',
    'process.clone-parent': 'CLONE_PARENT 分离创建者和父进程，继承等待归属与退出信号',
    'process.clone-parent-pid-namespace': 'PID 命名空间 init 拒绝 CLONE_PARENT，并能回收其子进程创建的同级进程',
    'process.clone-parent-job-control': 'CLONE_PARENT 向 guest 父进程报告停止、继续和退出事件',
    'process.clone-parent-orphan-job-control': 'CLONE_PARENT 在创建者退出后继续报告停止和继续事件',
    'process.waitid-events': 'waitid 分辨停止、继续及可保留的退出状态',
    'process.wait-owner': '__WNOTHREAD 子进程等待归属与创建线程退出后的移交',
    'process.wait-inline': '混合等待 inline 和宿主子进程，保留 WNOWAIT 与阻塞唤醒语义',
    'process.inline-sigchld': 'inline 子进程退出发送有状态的 SIGCHLD，并遵守父进程的掩码和 SA_NOCLDWAIT',
    'process.wait-rusage': 'wait4 和 waitid 子进程 CPU 时间与 WNOHANG、WNOWAIT 行为',
    'process.children-rusage': 'RUSAGE_CHILDREN 只累计已等待的子进程与后代 CPU 时间',
    'process.wait-clone-filter': 'fork 子进程的 __WCLONE 筛选和 __WALL 覆盖',
    'process.clone-exit-signal': '复制地址空间的 clone 子进程按退出信号等待及移交',
    'process.clone-sighand': 'vfork 模式共享信号处置、独立待处理信号及 exec 分离',
    'process.clone-files': 'vfork 模式共享 FD 表与 POSIX 锁及 exec 分离',
    'process.clone-fd-resources': '同时共享 FD 表和文件系统状态，子进程退出后保留管道和事件对象',
    'process.clone-fs': 'vfork 模式共享工作目录和 umask，FD 槽位各自独立',
    'process.clone-fs-fork': '普通 fork 复制调用方的共享文件系统状态',
    'process.inline-procfs': 'vfork 子进程的 procfs 读取私有 FD 槽位和工作目录',
    'process.inline-procfs-shared-fds': 'vfork 子进程的 procfs 读取共享 FD 槽位和私有工作目录',
    'process.perf-trace': '原装 perf trace 跨进程与线程',
    'process.perf-events': 'perf_event_open：软件计数、tracepoint、过滤器、mmap 环、唤醒与继承',
    'objects.scm-tmpfs': 'SCM_RIGHTS · tmpfs',
    'objects.scm-event': 'SCM_RIGHTS · 事件对象',
    'objects.scm-epoll': 'SCM_RIGHTS · epoll',
    'devices.serial-pty': '宿主串口 · PTY 对照',
    'devices.serial-pair': '宿主串口 · 虚拟端口对',
    'devices.serial-usb': '宿主串口 · USB 实物',
    'devices.audio-duplex': '桌面音频 · 播放与录音',
    'devices.audio-hotplug': '桌面音频 · 虚拟拔插',
    'devices.audio-device-switch': '桌面音频 · 设备枚举与切换',
    'devices.camera-hotplug-pcm-duplex': '摄像头虚拟拔插 · 同实例 PCM 双工',
    'devices.camera-hotplug-audio-duplex': '摄像头虚拟拔插 · 同实例 PulseAudio 双工',
    'snapshot.session': '整会话快照',
    'snapshot.reject-obsolete': '旧共享快照格式拒绝',
    'snapshot.restore': '快照恢复',
    'snapshot.pipe-async': '管道异步订阅跨宿主恢复',
    'desktop.checkpoint': '桌面快照冷恢复 · 模拟摄像头',
    'desktop.checkpoint-rollback': '桌面快照保存失败回滚',
    'isolation.host-boundary': '宿主隔离',
    'app.go-preempt': 'Go 抢占与 GC',
    'app.go-stress': '完整 Go 压测',
}

ALIASES = {
    'app.go-preempt-x86-64': 'app.go-preempt',
    'thread.clone-set-clear-tid': 'thread.pthread-tls-join',
    'loader.static-pie-x86-64': 'loader.static-pie',
    'fd.epoll-eventfd-x86-64': 'fd.epoll-eventfd',
    'fd.epoll-eventfd-aarch64': 'fd.epoll-eventfd',
    'rewrite.generated-code-x86-64': 'rewrite.generated-code',
    'isolation.windows-appcontainer': 'isolation.host-boundary',
    'isolation.raw-open': 'isolation.host-boundary',
    'isolation.inherited-fd': 'isolation.host-boundary',
    'net.udp-arm64': 'net.udp',
}
# NA: the platform cannot run the case at all (the report says why); it counts as a skip here.
OUTCOMES = {'PASS': '✅', 'FAIL': '失败', 'SKIP': '跳过', 'NA': '不适用'}
OUTCOME_ORDER = {'NA': 0, 'SKIP': 0, 'PASS': 1, 'FAIL': 2}


def atomic_write(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile('w', encoding='utf-8', dir=path.parent, delete=False) as stream:
        temporary = Path(stream.name)
        stream.write(content)
    try:
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


def read_lane(directory, platform):
    path = directory / f'{platform}.json'
    if path.is_file():
        return json.loads(path.read_text(encoding='utf-8'))
    return {'checks': {}, 'last_pass': None}


def write_lane(directory, platform, lane):
    atomic_write(directory / f'{platform}.json', json.dumps(lane, indent=2) + '\n')


def check_order(check):
    # A skip supplies an initial status but cannot replace an observed outcome.
    time = check.get('time')
    return (check['result'] not in ('SKIP', 'NA'), float('-inf') if time is None else time, OUTCOME_ORDER[check['result']])


def pass_order(batch):
    return (batch['time'], batch['checks'], batch['commit'] != '-') if batch else (float('-inf'), 0, False)


def seed_history(directory, seed):
    for platform, original in seed.items():
        if platform not in PLATFORMS:
            raise ValueError(f'unknown seed platform {platform}')
        lane = read_lane(directory, platform)
        for case, check in original['checks'].items():
            previous = lane['checks'].get(case)
            if case in CAPABILITIES and (not previous or check_order(check) > check_order(previous)):
                lane['checks'][case] = check
        if pass_order(original['last_pass']) > pass_order(lane['last_pass']):
            lane['last_pass'] = original['last_pass']
        write_lane(directory, platform, lane)


def report_platform(report):
    if 'platform' in report:
        return report['platform']
    # Older suite reports identify the backend and guest architecture separately.
    backend = report.get('backend')
    if backend == 'linux-native':
        return f'linux-native-{report.get("guest_arch")}'
    if backend == 'macos-runtime':
        return 'macos-arm64'
    if report.get('windows_runner', '').startswith('CrossOver'):
        return 'windows-crossover'
    return None


def record_report(directory, platform, report):
    if platform in ('windows-x64', 'windows-arm64') and report.get('windows_runner', '').startswith('CrossOver'):
        raise ValueError(f'{platform}: CrossOver reports belong to windows-crossover')
    actual = report_platform(report)
    if actual and actual != platform:
        raise ValueError(f'{platform}: report belongs to {actual}')
    outcomes = {}
    for row in report['results']:
        case = ALIASES.get(row['case'], row['case'])
        status = row['result']
        if status not in OUTCOMES:
            raise ValueError(f'{case}: unknown result {status}')
        if case in CAPABILITIES:
            outcomes.setdefault(case, []).append(status)
    if not outcomes:
        raise ValueError('the report contains no shared baseline cases')

    finished_at = report.get('finished_at')
    finished = None
    if finished_at:
        # Both built-in runners write ISO 8601 UTC times. Ignore unverified provenance on imports.
        parsed = datetime.fromisoformat(finished_at)
        if parsed.utcoffset() is None:
            raise ValueError('finished_at must include a timezone')
        finished = parsed.timestamp()
        finished_at = parsed.astimezone(timezone.utc).isoformat(timespec='seconds')
    commit = report.get('commit', '-')
    if not re.fullmatch(r'[0-9a-f]{40}|[0-9a-f]{64}|-', commit):
        raise ValueError('commit must be a full Git object ID or -')

    lane = read_lane(directory, platform)
    for case, trials in outcomes.items():
        previous = lane['checks'].get(case)
        check = {'result': max(trials, key=OUTCOME_ORDER.__getitem__), 'time': finished}
        if not previous or check_order(check) > check_order(previous):
            lane['checks'][case] = check

    if finished is not None and all(row['result'] == 'PASS' for row in report['results']):
        batch = {'time': finished, 'finished_at': finished_at, 'commit': commit, 'checks': len(outcomes)}
        if pass_order(batch) > pass_order(lane['last_pass']):
            lane['last_pass'] = batch
    write_lane(directory, platform, lane)


def render(directory):
    lanes = {platform: read_lane(directory, platform) for platform in PLATFORMS}
    lines = [
        '# 平台能力基线', '',
        '| 上次通过时间 | 提交号 | 平台 | 通过 | 失败 | 跳过 | 未测 | 上次通过批次用例数 |',
        '| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |',
    ]
    for platform, label in PLATFORMS.items():
        lane = lanes[platform]
        counts = Counter({'NA': 'SKIP'}.get(row['result'], row['result'])
                         for case, row in lane['checks'].items() if case in CAPABILITIES)
        last = lane['last_pass'] or {}
        revision = last.get('commit', '-')
        if revision != '-':
            revision = f'`{revision}`'
        lines.append(f"| {last.get('finished_at', '-')} | {revision} | {label} | {counts['PASS']} | "
                     f"{counts['FAIL']} | {counts['SKIP']} | {len(CAPABILITIES) - sum(counts.values())} | "
                     f"{last.get('checks', '-')} |")

    lines += ['', '上次通过时间为最近一个全部通过的采集批次时间。统计列使用各用例最近一次结果。',
              '时间使用 UTC。工作区不干净或缺少运行记录时，提交号为 `-`。能力表中的 ✅ 表示通过，`-` 表示尚无结果。', '',
              '| 能力 | ' + ' | '.join(PLATFORMS.values()) + ' |',
              '| --- | ' + ' | '.join('---' for _ in PLATFORMS) + ' |']
    for case, label in CAPABILITIES.items():
        cells = [OUTCOMES.get(lane['checks'].get(case, {}).get('result'), '-') for lane in lanes.values()]
        lines.append(f'| {label} | ' + ' | '.join(cells) + ' |')
    return '\n'.join(lines) + '\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path, help='directory containing saved platform statistics')
    parser.add_argument('--seed', type=Path, help='merge a checked-in snapshot of earlier platform results')
    parser.add_argument('--reports', type=Path, help='recursively merge JSON reports with platform metadata')
    parser.add_argument('--record', nargs=2, action='append', default=[], metavar=('PLATFORM', 'REPORT'),
                        help='merge a suite or probe JSON report for the named platform')
    parser.add_argument('--markdown', type=Path, help='default: BASELINE.md in the statistics directory')
    args = parser.parse_args()
    if args.seed:
        seed_history(args.directory, json.loads(args.seed.read_text(encoding='utf-8')))
    if args.reports:
        for path in sorted(args.reports.rglob('*.json')):
            report = json.loads(path.read_text(encoding='utf-8'))
            platform = report_platform(report)
            if platform not in PLATFORMS:
                parser.error(f'{path}: missing or unknown platform {platform!r}')
            record_report(args.directory, platform, report)
    for platform, report in args.record:
        if platform not in PLATFORMS:
            parser.error(f'unknown platform {platform}; choose from {", ".join(PLATFORMS)}')
        record_report(args.directory, platform, json.loads(Path(report).read_text(encoding='utf-8')))
    markdown = args.markdown or args.directory / 'BASELINE.md'
    atomic_write(markdown, render(args.directory))
    print(markdown)


if __name__ == '__main__':
    main()
