# Switch SD 卡日志测试版

先备份旧的 WinterMemories.nro。把压缩包内的 switch 目录合并到 SD 卡根目录，只替换同名 NRO，保留 data 和存档。按住 R 启动游戏进入全内存模式的 Homebrew Menu，再打开 WinterMemories。

复现后尽量等待两秒再正常退出。若卡死或闪退，先复制日志再重启游戏。关机后读卡，打包 /switch/WinterMemories/logs/，附上 BUILD.txt、触发步骤和大致时间。日志可能包含资源名、操作和脚本错误，请检查后再分享，无需上传游戏文件或存档。

- latest.log 为本次运行日志，errors.log 为警告与错误。时间从启动算起，单位为毫秒。
- previous.log 和 previous-errors.log 分别保留上一份日志。每份最多 2 MiB，启动或写满时轮转。
- 默认每秒写入，错误会触发帧末写入。突然断电、卡死或日志过多时可能丢失末尾记录。
- 要关闭日志，请创建空文件 /switch/WinterMemories/logs/disable.flag 并重启游戏。删除该文件后重启恢复。
