# v2.9.8-dev 验证清单

开发分支，不是正式发布，不烧录到生产使用的设备，先在试验板上验证。
目标是异常可恢复和失败可观察，不保证打印机硬件/固件自身死锁能靠网络盒解除。

## 自动化
- 使用 g++ -std=c++17 -Wall -Wextra -Werror tests/queue_policy_test.cpp -o queue-test 并运行
- Arduino core 固定 3.3.10，使用 README 的 4MB OTA FQBN 编译
- 抽取 web_ui.cpp 的 script 后 node --check

## 真机门槛（待验证）
- Epson 1390 与 HP（记录 VID/PID、驱动版本、选中接口、原机型策略）；另选实际支持的 Canon / 标准 USB Printer Class。
- 各 20 次单页及多页真实作业，0/1/5/15/30/60 秒提交间隔；A3 高分辨率大任务。
- 电脑 A/B/C + IPP 同时提交，验证 queue.id、FIFO、等待取消及第四项上限、超时关闭、USB/IP 不得在任务活动/等待时接管。
- 作业中分别注入 0.5%、1%、5% 丢包，200ms/1s/2s 延迟抖动，TCP 暂停 2/5/10s；观察字节计数和完整实际出纸。Raw 静默超过 15s 的兼容启发式仍可能提前结束，验证不同客户端后才调整阈值。
- 实际断 WiFi 2/5/15/30 秒、重启路由器、DHCP 换地址。原连接不得串进新作业；报告中断或已发送/确认失败，不自动重放。
- 15 秒无数据的 TCP 探测，等待队列取消、长时间空闲后打印、USB 拔插、缺纸/忙/卡纸，局部写失败及回读背压。后续作业要么正常打印，要么出现明确待恢复状态；网页不应死锁。
- USB/IP 与 Raw/IPP 分别独占，异常断开后恢复 IN，确认等待队列状态。
- 通过 /api/status 记录 queue、diagnostics、printerError、stats、USB枚举和真实打印纸张结果；/api/debug 记录崩溃及未释放传输。勿把 TCP 成功或“已发送”当成物理出纸证明。

未满足前不得标记为可商用稳定版。故障期间优先保存日志，不在现场盲目重试或强行 free SDK transfer。
