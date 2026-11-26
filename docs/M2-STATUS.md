# M2 进展（2026-11-26 22:55）

## 本轮修复
- **sidecar 守卫改用 raw 映射**：新增 `guest_to_host_raw()`（不解析最终路径的 sidecar），修复 `utimensat/chmod` 对 `.dpkg-new` 软链检查失败（之前 remap_sys_path 会把最终 sidecar 解析成 target 导致守卫漏判）。dirfd 版本同样改用 raw。
- 之前已落地：errno 语义、假 root stat 归属、dirfd sidecar、`unlinkat(AT_REMOVEDIR)`、symlink 物化为硬链/拷贝、debconf 钩子禁用、标准目录预建。

## M2 现状
- shell/管道/sed/awk/find/git 全流程、jq、curl 已可用（curl 已 ii 安装）。
- openssh-client 仍失败：`libxmuu1` `dpkg -i` 返回 1（解包时间戳/sidecar 相关），openssh-client postinst 退出 127（维护脚本内命令缺失），需下轮定位。
- apt 状态因多次失败安装有部分 iU/iHR 包，需要继续逐包清理。

## 下一步
1. 用 `grep -aE 'dpkg|error' /tmp/dp.log` 抓 libxmuu1 具体错误并修（大概率仍是 sidecar/.dpkg-new 组合）。
2. 修 openssh-client postinst 127（用 `sh -x` 跑 postinst 定位缺失命令）。
3. 清理 dpkg 状态后重跑 M2，目标 16/16。
