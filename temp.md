root@debian:~/NetP# sudo src/cpp/netpredictor ens33
================================================
  NetPredictor V-Max - Elastic & Normalized    
  Ratio-Norm | Adaptive-Sample | Elastic-BW    
================================================
Interface: ens33
Mode: TCP (White-box + BBR) | UDP (Probe-Assisted)
=== TinyNN Model Info ===
Input dim: 5
Hidden dim: 8
Output dim: 1
Learning rate: 0.01
Scale factor: 256
Total parameters: 57
BPF program loaded successfully

╔══════════════════════════════════════════════════════════╗
║  启动热身模式                                            ║
║  采样率: 50%  目标样本: 300                        ║
║  请产生网络流量以加速训练...                             ║
╚══════════════════════════════════════════════════════════╝

Policy: mode=1, threshold=60, ai=1
Initial weights uploaded to kernel
Budget maps initialized (config/status split)
Split maps initialized (probe/budget/report)
BPF program fd: 16
Interface ens33 index: 2
libbpf: Kernel error message: Exclusivity flag on, cannot modify
TC clsact qdisc already exists, reusing
BPF program attached to ens33 egress:
  prog_id:  269
  handle:   1
  priority: 49152
[Probe] 🚀 侧信道探测引擎已启动 (3-Tier: Game→DNS→ICMP)

NetPredictor V-Max+ is running. Press Ctrl+C to stop.
Use: sudo cat /sys/kernel/debug/tracing/trace_pipe
to see kernel debug messages.

[Budget] 🛡️ 三层防线配额管理器已启动 (竞态修复版)
[Budget] ✓ Per-CPU 配额初始化完成 (possible CPUs: 128)
[Probe] 🎯 锁定游戏服务器: 198.18.1.70 (侧信道激活)
[热身中] 进度: 0% (1/300 样本) 预测:49  [Probe] 🎯 锁定游戏服务器: 198.18.1.76 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.124 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.139 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.138 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.0.59 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.157 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.0.230 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.157 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.138 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.0.38 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.157 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.160 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.165 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.138 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.163 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.0.5 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.163 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.160 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.139 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.224 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.233 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.224 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.224 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.224 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.235 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[热身中] 进度: 16% (50/300 样本) 预测:0  [Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.235 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.240 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.239 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.234 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.235 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.239 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.70 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.236 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.1.70 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.2.21 (侧信道激活)
[Probe] 🎯 锁定游戏服务器: 198.18.2.22 (侧信道激活)
[热身中] 进度: 83% (250/300 样本) 预测:33  
╔══════════════════════════════════════════════════════════╗
║  ✓ 热身完成！已训练 300 个样本
║  → 切换到正常模式 (采样率: 5%)
╚══════════════════════════════════════════════════════════╝

[UDP 192.168.216.128:49209]  Pos:0.3 Dev:0.0 Vel:-0.2 Acc:-0.0 | 预测:30 内核:26 GT:~
    ⚠️ UDP 探测置信度较低: 67%, 降低训练权重
[UDP 192.168.216.128:49209]  Pos:1.4 Dev:-0.0 Vel:0.1 Acc:0.0 | 预测:23 内核:23 GT:~
    ⚠️ UDP 探测置信度较低: 67%, 降低训练权重
[Probe] 198.18.2.22 TCP:585μs ICMP:277μs Base:353μs Δ:47μs Risk:0% Conf:28%
[UDP 192.168.216.128:49209]  Pos:5.8 Dev:1.9 Vel:3.9 Acc:0.0 | 预测:4 内核:4 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.1 Dev:-0.4 Vel:1.7 Acc:-0.3 | 预测:23 内核:1 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.1 Dev:-0.6 Vel:-0.3 Acc:-0.1 | 预测:31 内核:28 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.2 Dev:-0.2 Vel:-0.6 Acc:-0.0 | 预测:30 内核:28 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.3 Dev:-0.1 Vel:-0.7 Acc:0.0 | 预测:29 内核:30 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.1 Dev:-0.1 Vel:-0.7 Acc:-0.0 | 预测:29 内核:29 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.6 Dev:0.2 Vel:-0.5 Acc:0.0 | 预测:29 内核:29 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.4 Dev:-0.1 Vel:-0.4 Acc:-0.0 | 预测:29 内核:23 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[UDP 192.168.216.128:49209]  Pos:0.2 Dev:-0.2 Vel:-0.5 Acc:-0.0 | 预测:30 内核:23 GT:~
    ❌ UDP 探测置信度过低: 28%, 跳过训练
[Probe] 198.18.2.22 TCP:1486μs ICMP:513μs Base:358μs Δ:544μs Risk:1% Conf:2%
[Probe] 198.18.2.22 TCP:4065μs ICMP:354μs Base:363μs Δ:1475μs Risk:2% Conf:0%
[Probe] 198.18.2.22 TCP:1638μs ICMP:566μs Base:368μs Δ:626μs Risk:1% Conf:2%
[Probe] 198.18.2.22 TCP:991μs ICMP:369μs Base:373μs Δ:244μs Risk:0% Conf:8%
[Probe] 198.18.2.22 TCP:1119μs ICMP:493μs Base:378μs Δ:365μs Risk:0% Conf:22%
[Probe] 198.18.2.22 TCP:732μs ICMP:312μs Base:383μs Δ:97μs Risk:0% Conf:19%
[UDP 192.168.216.128:49209]  Pos:0.0 Dev:13.4 Vel:6.3 Acc:-0.8 | 预测:5 内核:0 GT:~
    ❌ UDP 探测置信度过低: 19%, 跳过训练
[Probe] 198.18.2.22 TCP:1167μs ICMP:330μs Base:388μs Δ:276μs Risk:0% Conf:0%
[Probe] 198.18.2.22 TCP:493μs ICMP:183μs Base:307μs Δ:0μs Risk:0% Conf:8%
[Probe] 198.18.2.22 TCP:1239μs ICMP:220μs Base:317μs Δ:310μs Risk:0% Conf:0%
[Probe] 198.18.2.22 TCP:480μs ICMP:160μs Base:288μs Δ:0μs Risk:0% Conf:0%
[Probe] 198.18.2.22 TCP:1676μs ICMP:502μs Base:293μs Δ:678μs Risk:1% Conf:0%
[Probe] 198.18.2.22 TCP:1014μs ICMP:354μs Base:298μs Δ:320μs Risk:0% Conf:3%
[Probe] 🎯 锁定游戏服务器: 198.18.2.24 (侧信道激活)
[UDP 192.168.216.128:57992]  Pos:22.9 Dev:10.4 Vel:6.0 Acc:1.5 | 预测:0 内核:0 GT:~
    ❌ UDP 探测置信度过低: 3%, 跳过训练
[Probe] 198.18.2.24 TCP:1378μs ICMP:441μs Base:815μs Δ:0μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:924μs ICMP:356μs Base:583μs Δ:0μs Risk:0% Conf:11%
[Probe] 198.18.2.24 TCP:890μs ICMP:373μs Base:579μs Δ:0μs Risk:0% Conf:18%
[Probe] 198.18.2.24 TCP:1236μs ICMP:429μs Base:584μs Δ:167μs Risk:0% Conf:3%
[Probe] 198.18.2.24 TCP:2510μs ICMP:462μs Base:589μs Δ:692μs Risk:1% Conf:0%
[Probe] 198.18.2.24 TCP:1098μs ICMP:484μs Base:594μs Δ:135μs Risk:0% Conf:22%
[Probe] 198.18.2.24 TCP:1055μs ICMP:420μs Base:599μs Δ:75μs Risk:0% Conf:13%
[Probe] 198.18.2.24 TCP:969μs ICMP:385μs Base:604μs Δ:14μs Risk:0% Conf:13%
[Probe] 198.18.2.24 TCP:960μs ICMP:499μs Base:609μs Δ:74μs Risk:0% Conf:36%
[Probe] 198.18.2.24 TCP:1022μs ICMP:401μs Base:614μs Δ:35μs Risk:0% Conf:12%
[Probe] 198.18.2.24 TCP:835μs ICMP:406μs Base:577μs Δ:0μs Risk:0% Conf:30%
[Probe] 198.18.2.24 TCP:1000μs ICMP:408μs Base:582μs Δ:62μs Risk:0% Conf:15%
[Probe] 198.18.2.24 TCP:1056μs ICMP:472μs Base:509μs Δ:196μs Risk:0% Conf:23%
[Probe] 198.18.2.24 TCP:1080μs ICMP:511μs Base:514μs Δ:224μs Risk:0% Conf:28%
[Probe] 198.18.2.24 TCP:981μs ICMP:424μs Base:519μs Δ:127μs Risk:0% Conf:20%
[Probe] 198.18.2.24 TCP:984μs ICMP:635μs Base:524μs Δ:250μs Risk:0% Conf:56%
[Probe] 198.18.2.24 TCP:1125μs ICMP:489μs Base:529μs Δ:214μs Risk:0% Conf:21%
[Probe] 198.18.2.24 TCP:988μs ICMP:468μs Base:534μs Δ:142μs Risk:0% Conf:28%
[Probe] 198.18.2.24 TCP:1120μs ICMP:270μs Base:539μs Δ:71μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1155μs ICMP:501μs Base:544μs Δ:218μs Risk:0% Conf:21%
[Probe] 198.18.2.24 TCP:990μs ICMP:434μs Base:549μs Δ:107μs Risk:0% Conf:21%
[Probe] 198.18.2.24 TCP:837μs ICMP:470μs Base:554μs Δ:62μs Risk:0% Conf:43%
[Probe] 198.18.2.24 TCP:1032μs ICMP:323μs Base:559μs Δ:47μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1023μs ICMP:416μs Base:564μs Δ:94μs Risk:0% Conf:15%
[Probe] 198.18.2.24 TCP:1087μs ICMP:341μs Base:569μs Δ:70μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1192μs ICMP:257μs Base:574μs Δ:57μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1051μs ICMP:324μs Base:579μs Δ:35μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1073μs ICMP:458μs Base:584μs Δ:120μs Risk:0% Conf:19%
[Probe] 198.18.2.24 TCP:1113μs ICMP:436μs Base:589μs Δ:117μs Risk:0% Conf:12%
[Probe] 198.18.2.24 TCP:899μs ICMP:283μs Base:529μs Δ:0μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:930μs ICMP:240μs Base:312μs Δ:204μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:544μs ICMP:810μs Base:317μs Δ:386μs Risk:0% Conf:60%
[Probe] 198.18.2.24 TCP:994μs ICMP:258μs Base:322μs Δ:230μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:853μs ICMP:613μs Base:327μs Δ:382μs Risk:0% Conf:67%
[Probe] 198.18.2.24 TCP:538μs ICMP:193μs Base:332μs Δ:0μs Risk:0% Conf:5%
[Probe] 198.18.2.24 TCP:829μs ICMP:405μs Base:337μs Δ:237μs Risk:0% Conf:31%
[Probe] 198.18.2.24 TCP:162537μs ICMP:21344μs Base:342μs Δ:77479μs Risk:100% Conf:0%
[Probe] 198.18.2.24 TCP:682μs ICMP:250μs Base:347μs Δ:75μs Risk:0% Conf:7%
[Probe] 198.18.2.24 TCP:1890μs ICMP:197μs Base:352μs Δ:522μs Risk:1% Conf:0%
[Probe] 198.18.2.24 TCP:574μs ICMP:188μs Base:342μs Δ:0μs Risk:0% Conf:0%
[TCP 192.168.216.128:52230]  Pos:1.4 Dev:0.1 Vel:-0.0 Acc:0.0 | 预测:23 内核:23 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:596μs ICMP:420μs Base:347μs Δ:143μs Risk:0% Conf:65%
[Probe] 198.18.2.24 TCP:2046μs ICMP:348μs Base:352μs Δ:675μs Risk:1% Conf:0%
[TCP 192.168.216.128:52230]  Pos:1.1 Dev:0.1 Vel:-0.0 Acc:0.0 | 预测:25 内核:25 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:863μs ICMP:2182μs Base:357μs Δ:1297μs Risk:2% Conf:13%
[Probe] 198.18.2.24 TCP:404μs ICMP:194μs Base:278μs Δ:0μs Risk:0% Conf:29%
[TCP 192.168.216.128:52230]  Pos:0.7 Dev:-0.1 Vel:-0.0 Acc:-0.0 | 预测:27 内核:27 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:577μs ICMP:247μs Base:283μs Δ:96μs Risk:0% Conf:19%
[TCP 192.168.216.128:52230]  Pos:0.6 Dev:-0.2 Vel:-0.1 Acc:-0.0 | 预测:29 内核:28 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:875μs ICMP:2301μs Base:288μs Δ:1442μs Risk:2% Conf:10%
[Probe] 198.18.2.24 TCP:898μs ICMP:459μs Base:293μs Δ:341μs Risk:0% Conf:35%
[Probe] 198.18.2.24 TCP:1107μs ICMP:488μs Base:298μs Δ:437μs Risk:0% Conf:22%
[Probe] 198.18.2.24 TCP:823μs ICMP:335μs Base:303μs Δ:227μs Risk:0% Conf:15%
[TCP 192.168.216.128:52230]  Pos:0.4 Dev:-0.3 Vel:-0.1 Acc:-0.0 | 预测:31 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[TCP 192.168.216.128:52230]  Pos:0.4 Dev:-0.4 Vel:-0.2 Acc:-0.0 | 预测:31 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:929μs ICMP:337μs Base:308μs Δ:265μs Risk:0% Conf:6%
[TCP 192.168.216.128:52230]  Pos:0.4 Dev:-0.4 Vel:-0.2 Acc:-0.0 | 预测:31 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:923μs ICMP:-1μs Base:313μs Δ:610μs Risk:1% Conf:6%
[Probe] 198.18.2.24 TCP:724μs ICMP:322μs Base:318μs Δ:164μs Risk:0% Conf:23%
[Probe] 198.18.2.24 TCP:998μs ICMP:432μs Base:323μs Δ:335μs Risk:0% Conf:20%
[Probe] 198.18.2.24 TCP:2167μs ICMP:739μs Base:328μs Δ:982μs Risk:1% Conf:1%
[TCP 192.168.216.128:52230]  Pos:0.4 Dev:-0.3 Vel:-0.2 Acc:-0.0 | 预测:31 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:1022μs ICMP:462μs Base:333μs Δ:353μs Risk:0% Conf:24%
[TCP 192.168.216.128:52230]  Pos:0.4 Dev:-0.3 Vel:-0.3 Acc:-0.0 | 预测:31 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:927μs ICMP:349μs Base:338μs Δ:242μs Risk:0% Conf:9%
[Probe] 198.18.2.24 TCP:1059μs ICMP:542μs Base:343μs Δ:405μs Risk:0% Conf:35%
[Probe] 198.18.2.24 TCP:1668μs ICMP:-1μs Base:348μs Δ:1320μs Risk:2% Conf:0%
[Probe] 198.18.2.24 TCP:732μs ICMP:234μs Base:353μs Δ:80μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:778μs ICMP:290μs Base:358μs Δ:127μs Risk:0% Conf:8%
[Probe] 198.18.2.24 TCP:1036μs ICMP:435μs Base:363μs Δ:312μs Risk:0% Conf:18%
[Probe] 198.18.2.24 TCP:778μs ICMP:312μs Base:368μs Δ:130μs Risk:0% Conf:14%
[Probe] 198.18.2.24 TCP:5535μs ICMP:282μs Base:373μs Δ:2010μs Risk:4% Conf:0%
[Probe] 198.18.2.24 TCP:866μs ICMP:378μs Base:378μs Δ:195μs Risk:0% Conf:21%
[Probe] 198.18.2.24 TCP:1138μs ICMP:302μs Base:383μs Δ:253μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:675μs ICMP:270μs Base:388μs Δ:44μs Risk:0% Conf:14%
[TCP 192.168.216.128:52230]  Pos:0.8 Dev:-0.1 Vel:-0.3 Acc:0.0 | 预测:30 内核:27 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:798μs ICMP:202μs Base:393μs Δ:47μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1260μs ICMP:433μs Base:398μs Δ:365μs Risk:0% Conf:2%
[Probe] 198.18.2.24 TCP:1320μs ICMP:316μs Base:403μs Δ:314μs Risk:0% Conf:0%
[TCP 192.168.216.128:52230]  Pos:0.6 Dev:-0.1 Vel:-0.3 Acc:-0.0 | 预测:31 内核:28 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:634μs ICMP:200μs Base:373μs Δ:0μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:960μs ICMP:353μs Base:378μs Δ:217μs Risk:0% Conf:7%
[Probe] 198.18.2.24 TCP:1002μs ICMP:416μs Base:383μs Δ:267μs Risk:0% Conf:17%
[Probe] 198.18.2.24 TCP:897μs ICMP:318μs Base:388μs Δ:161μs Risk:0% Conf:4%
[Probe] 198.18.2.24 TCP:1084μs ICMP:337μs Base:393μs Δ:242μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1001μs ICMP:306μs Base:398μs Δ:186μs Risk:0% Conf:0%
[TCP 192.168.216.128:52230]  Pos:0.5 Dev:-0.1 Vel:-0.3 Acc:-0.0 | 预测:32 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[TCP 192.168.216.128:52230]  Pos:0.5 Dev:-0.2 Vel:-0.3 Acc:-0.0 | 预测:32 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:1089μs ICMP:-1μs Base:403μs Δ:686μs Risk:1% Conf:0%
[TCP 192.168.216.128:52230]  Pos:1.3 Dev:0.2 Vel:-0.3 Acc:0.1 | 预测:29 内核:25 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:940μs ICMP:558μs Base:408μs Δ:302μs Risk:0% Conf:48%
[TCP 192.168.216.128:52230]  Pos:1.3 Dev:0.3 Vel:-0.2 Acc:0.0 | 预测:29 内核:25 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:643μs ICMP:305μs Base:413μs Δ:27μs Risk:0% Conf:28%
[Probe] 198.18.2.24 TCP:772μs ICMP:2754μs Base:418μs Δ:1543μs Risk:3% Conf:0%
[Probe] 198.18.2.24 TCP:1402μs ICMP:329μs Base:423μs Δ:335μs Risk:0% Conf:0%
[TCP 192.168.216.128:52230]  Pos:0.6 Dev:0.1 Vel:-0.2 Acc:-0.0 | 预测:32 内核:28 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:1128μs ICMP:376μs Base:428μs Δ:248μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1010μs ICMP:418μs Base:433μs Δ:221μs Risk:0% Conf:17%
[Probe] 198.18.2.24 TCP:-1μs ICMP:587μs Base:438μs Δ:149μs Risk:0% Conf:47%
[Probe] 198.18.2.24 TCP:808μs ICMP:214μs Base:443μs Δ:8μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:693μs ICMP:348μs Base:448μs Δ:38μs Risk:0% Conf:33%
[Probe] 198.18.2.24 TCP:986μs ICMP:371μs Base:453μs Δ:164μs Risk:0% Conf:9%
[Probe] 198.18.2.24 TCP:1310μs ICMP:-1μs Base:458μs Δ:852μs Risk:1% Conf:0%
[Probe] 198.18.2.24 TCP:-1μs ICMP:539μs Base:463μs Δ:76μs Risk:0% Conf:16%
[TCP 192.168.216.128:52230]  Pos:0.7 Dev:0.0 Vel:-0.2 Acc:0.0 | 预测:32 内核:28 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:667μs ICMP:283μs Base:436μs Δ:0μs Risk:0% Conf:19%
[Probe] 198.18.2.24 TCP:701μs ICMP:320μs Base:441μs Δ:31μs Risk:0% Conf:25%
[Probe] 198.18.2.24 TCP:680μs ICMP:-1μs Base:446μs Δ:234μs Risk:0% Conf:27%
[Probe] 198.18.2.24 TCP:811μs ICMP:271μs Base:451μs Δ:36μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1279μs ICMP:392μs Base:456μs Δ:290μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:609μs ICMP:345μs Base:450μs Δ:0μs Risk:0% Conf:44%
[Probe] 198.18.2.24 TCP:1589μs ICMP:547μs Base:455μs Δ:508μs Risk:1% Conf:2%
[Probe] 198.18.2.24 TCP:1066μs ICMP:-1μs Base:460μs Δ:606μs Risk:1% Conf:35%
[TCP 192.168.216.128:52230]  Pos:0.7 Dev:-0.0 Vel:-0.2 Acc:-0.0 | 预测:33 内核:28 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:977μs ICMP:-1μs Base:465μs Δ:512μs Risk:1% Conf:43%
[Probe] 198.18.2.24 TCP:-1μs ICMP:593μs Base:470μs Δ:123μs Risk:0% Conf:51%
[Probe] 198.18.2.24 TCP:920μs ICMP:2068μs Base:475μs Δ:1133μs Risk:2% Conf:23%
[Probe] 198.18.2.24 TCP:802μs ICMP:238μs Base:463μs Δ:0μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:-1μs ICMP:465μs Base:468μs Δ:0μs Risk:0% Conf:46%
[Probe] 198.18.2.24 TCP:1006μs ICMP:-1μs Base:473μs Δ:533μs Risk:1% Conf:26%
[Probe] 198.18.2.24 TCP:-1μs ICMP:484μs Base:478μs Δ:6μs Risk:0% Conf:29%
[Probe] 198.18.2.24 TCP:1011μs ICMP:-1μs Base:483μs Δ:528μs Risk:1% Conf:29%
[TCP 192.168.216.128:52230]  Pos:0.5 Dev:-0.1 Vel:-0.3 Acc:-0.0 | 预测:34 内核:29 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:1557μs ICMP:3007μs Base:488μs Δ:1939μs Risk:3% Conf:36%
[Probe] 198.18.2.24 TCP:522μs ICMP:384μs Base:439μs Δ:0μs Risk:0% Conf:69%
[Probe] 198.18.2.24 TCP:556μs ICMP:219μs Base:353μs Δ:0μs Risk:0% Conf:13%
[Probe] 198.18.2.24 TCP:323μs ICMP:174μs Base:233μs Δ:0μs Risk:0% Conf:40%
[Probe] 198.18.2.24 TCP:561μs ICMP:165μs Base:238μs Δ:85μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:447μs ICMP:186μs Base:243μs Δ:47μs Risk:0% Conf:17%
[Probe] 198.18.2.24 TCP:1087μs ICMP:188μs Base:248μs Δ:299μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1007μs ICMP:189μs Base:253μs Δ:263μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:359μs ICMP:215μs Base:258μs Δ:14μs Risk:0% Conf:49%
[TCP 192.168.216.128:52230]  Pos:1.1 Dev:0.1 Vel:-0.2 Acc:0.0 | 预测:31 内核:26 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.24 TCP:1198μs ICMP:569μs Base:263μs Δ:557μs Risk:1% Conf:28%
[Probe] 198.18.2.24 TCP:653μs ICMP:217μs Base:268μs Δ:123μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:362μs ICMP:2367μs Base:273μs Δ:1292μs Risk:2% Conf:0%
[Probe] 198.18.2.24 TCP:372μs ICMP:227μs Base:278μs Δ:7μs Risk:0% Conf:51%
[Probe] 198.18.2.24 TCP:708μs ICMP:359μs Base:283μs Δ:215μs Risk:0% Conf:34%
[Probe] 198.18.2.24 TCP:869μs ICMP:2258μs Base:288μs Δ:1414μs Risk:2% Conf:11%
[Probe] 198.18.2.24 TCP:385μs ICMP:192μs Base:269μs Δ:0μs Risk:0% Conf:33%
[Probe] 198.18.2.24 TCP:1018μs ICMP:275μs Base:274μs Δ:298μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:520μs ICMP:708μs Base:279μs Δ:353μs Risk:0% Conf:69%
[Probe] 198.18.2.24 TCP:564μs ICMP:186μs Base:284μs Δ:53μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:885μs ICMP:196μs Base:289μs Δ:182μs Risk:0% Conf:0%
[Probe] 198.18.2.24 TCP:1361μs ICMP:2500μs Base:294μs Δ:1750μs Risk:3% Conf:40%
[Probe] ⚠️  目标 198.18.2.24 不可达，降级至: 198.18.2.22
[Probe] 198.18.2.22 TCP:-1μs ICMP:711μs Base:303μs Δ:408μs Risk:0% Conf:37%
[Probe] 198.18.2.22 TCP:-1μs ICMP:572μs Base:308μs Δ:264μs Risk:0% Conf:18%
[Probe] 198.18.2.22 TCP:1028μs ICMP:-1μs Base:313μs Δ:715μs Risk:1% Conf:43%
[Probe] ⚠️  目标 198.18.2.22 不可达，降级至: 198.18.2.21
[Probe] 198.18.2.21 TCP:904μs ICMP:-1μs Base:446μs Δ:458μs Risk:0% Conf:67%
[Probe] 198.18.2.21 TCP:1059μs ICMP:441μs Base:456μs Δ:232μs Risk:0% Conf:17%
[Probe] 198.18.2.21 TCP:1035μs ICMP:420μs Base:461μs Δ:205μs Risk:0% Conf:15%
[Probe] 198.18.2.21 TCP:1132μs ICMP:560μs Base:466μs Δ:322μs Risk:0% Conf:32%
[Probe] 198.18.2.21 TCP:1569μs ICMP:-1μs Base:471μs Δ:1098μs Risk:2% Conf:5%
[Probe] 198.18.2.21 TCP:938μs ICMP:400μs Base:476μs Δ:139μs Risk:0% Conf:19%
[Probe] 198.18.2.21 TCP:1015μs ICMP:507μs Base:481μs Δ:229μs Risk:0% Conf:33%
[Probe] 198.18.2.21 TCP:1216μs ICMP:-1μs Base:486μs Δ:730μs Risk:1% Conf:17%
[Probe] 198.18.2.21 TCP:940μs ICMP:407μs Base:491μs Δ:129μs Risk:0% Conf:20%
[Probe] 198.18.2.21 TCP:932μs ICMP:523μs Base:496μs Δ:190μs Risk:0% Conf:43%
[Probe] 198.18.2.21 TCP:2252μs ICMP:1093μs Base:501μs Δ:1055μs Risk:2% Conf:30%
[Probe] 198.18.2.21 TCP:-1μs ICMP:635μs Base:506μs Δ:129μs Risk:0% Conf:0%
[Probe] 198.18.2.21 TCP:1083μs ICMP:585μs Base:511μs Δ:273μs Risk:0% Conf:40%
[Probe] 198.18.2.21 TCP:1557μs ICMP:495μs Base:516μs Δ:403μs Risk:0% Conf:0%
[Probe] 198.18.2.21 TCP:938μs ICMP:453μs Base:521μs Δ:126μs Risk:0% Conf:30%
[Probe] 198.18.2.21 TCP:-1μs ICMP:539μs Base:526μs Δ:13μs Risk:0% Conf:45%
[TCP 192.168.216.128:59416]  Pos:1.0 Dev:0.0 Vel:0.0 Acc:0.0 | 预测:31 内核:25 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.21 TCP:913μs ICMP:-1μs Base:531μs Δ:382μs Risk:0% Conf:48%
[TCP 192.168.216.128:59416]  Pos:1.0 Dev:0.0 Vel:0.0 Acc:0.0 | 预测:32 内核:25 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.21 TCP:1208μs ICMP:615μs Base:536μs Δ:316μs Risk:0% Conf:34%
[Probe] 198.18.2.21 TCP:879μs ICMP:602μs Base:541μs Δ:171μs Risk:0% Conf:62%
[Probe] 198.18.2.21 TCP:-1μs ICMP:561μs Base:546μs Δ:15μs Risk:0% Conf:55%
[Probe] 198.18.2.21 TCP:1342μs ICMP:457μs Base:551μs Δ:260μs Risk:0% Conf:1%
[Probe] 198.18.2.21 TCP:1245μs ICMP:814μs Base:556μs Δ:430μs Risk:0% Conf:58%
[Probe] 198.18.2.21 TCP:-1μs ICMP:722μs Base:561μs Δ:161μs Risk:0% Conf:46%
[Probe] 198.18.2.21 TCP:795μs ICMP:445μs Base:566μs Δ:19μs Risk:0% Conf:43%
[Probe] 198.18.2.21 TCP:1570μs ICMP:484μs Base:571μs Δ:347μs Risk:0% Conf:0%
[Probe] 198.18.2.21 TCP:788μs ICMP:375μs Base:540μs Δ:0μs Risk:0% Conf:28%
[Probe] 198.18.2.21 TCP:940μs ICMP:623μs Base:545μs Δ:204μs Risk:0% Conf:59%
[Probe] 198.18.2.21 TCP:-1μs ICMP:694μs Base:550μs Δ:144μs Risk:0% Conf:69%
[Probe] 198.18.2.21 TCP:461μs ICMP:214μs Base:312μs Δ:0μs Risk:0% Conf:26%
[Probe] 198.18.2.21 TCP:1918μs ICMP:3653μs Base:317μs Δ:2642μs Risk:5% Conf:37%
[Probe] 198.18.2.21 TCP:1237μs ICMP:262μs Base:322μs Δ:330μs Risk:0% Conf:0%
[TCP 192.168.216.128:59416]  Pos:0.6 Dev:-0.1 Vel:-0.2 Acc:-0.0 | 预测:34 内核:28 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[TCP 192.168.216.128:59416]  Pos:0.9 Dev:0.1 Vel:-0.1 Acc:0.0 | 预测:33 内核:26 GT:LOSS!
    ⚠️  检测到真实丢包！正在强化学习...
[Probe] 198.18.2.21 TCP:995μs ICMP:266μs Base:327μs Δ:230μs Risk:0% Conf:0%
[Probe] 198.18.2.21 TCP:-1μs ICMP:449μs Base:332μs Δ:117μs Risk:0% Conf:24%
[Probe] 198.18.2.21 TCP:700μs ICMP:-1μs Base:337μs Δ:363μs Risk:0% Conf:56%
[Probe] 198.18.2.21 TCP:1199μs ICMP:-1μs Base:342μs Δ:857μs Risk:1% Conf:8%
^C
Shutting down...
[Budget] 配额管理器已停止
[Probe] 198.18.2.21 TCP:1079μs ICMP:-1μs Base:347μs Δ:732μs Risk:1% Conf:17%
[Probe] 侧信道探测引擎已停止

=== NetPredictor V-Max+ Statistics ===
Packets: 5382
TCP Flows: 4259
UDP Flows: 1123
Predicted: 1491
High Risk: 2232
QoS Applied: 2027
Real Loss: 34
Clones Sent: 225
Clones Blocked: 79

--- CPU Optimization (Fast Path) ---
⚡ Fast Path Efficiency: 97.9% (DSCP Skip: 227, Small Pkt Skip: 246394, Full Path: 5382)

--- Mechanical Gating (V-Max+) ---
🔧 Gating: Fast=1056 Slow=3198 (24.8% skipped AI)
⚠️  Gating Miss: 0 (0.00% of fast path)
NetPredictor V-Max stopped. Total training samples: 326
