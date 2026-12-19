# v0.2.0 Switch 测试说明

测试环境为本地 Ryujinx，1080p 输出。两款游戏各测一次。帧率按引擎提交画面的时间戳计算，包含可能重复的画面。没有在 Switch 实机测试。

## OP 播放

《夜明前的琉璃色》的 640×480、24 FPS MPEG-1 OP 使用发布版 NSO 播放，完整结束后回到标题。135.15 秒内提交 3216 帧，共解码 3239 帧，平均 23.80 FPS。最长提交间隔 118 ms。音频样本计数已排空，未听测音画同步。

## 动态立绘

《ONE NIGHT AFTER》使用同源测试构建进入正文，测试构建支持自动输入和耗时记录。四次角色切换间隔为 579、629、546、472 ms。角色介绍和车厢过场各采样 1.5 秒，分别为 16.00 和 34.67 FPS。换角仍会停顿，动态立绘尚未稳定达到 30 FPS。

## 安装和验证

NRO 可放入 SD 卡的 switch/openbgi 目录，游戏资源放在 NRO 旁的 romfs 子目录。NSO 用于 ExeFS 的 main。请自行提供合法拥有的游戏资源。NRO 未单独进行本轮模拟器测试。发布标签为 v0.2.0，沿用原有 NACP 内部版本号 1.0.0。

在仓库根目录使用 Python 3 和 GCC 运行以下回归测试。

    python verify_graphics.py
    python verify_recent.py
    python verify_layers.py
