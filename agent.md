# Hephaestus 开发说明

先读 [板级说明](devices/baldur/README.md)、[适配记录](devices/baldur/porting.toml) 和 [框架文档](docs/)。项目名称是 Hephaestus，内部板名为 baldur。框架来自 UniXNU/UniXNU，历史板级基础来自 buhuisi/UniXNU-baldur。

- 在 device/baldur 分支的根目录维护设备。同步 main 时把同一份树合并进 devices/baldur，保留上游提交历史。发布前核对 `git rev-parse main:devices/baldur` 与 `git rev-parse 'device/baldur^{tree}'`。
- 目标为 TB323FU 的 macOS 27.3 26C5035r，显式指定系统配置。板级默认系统仍为 iPadOS。实验机的启动参数不等于通用打包默认值。
- 保持正常与日志两项、多点直触和原生分辨率。实测记录区分合成测试、硬件回读、可见画面和应用实际提交。调频请求与实测时钟分别记录。
- 设备分支提交时同步 porting.toml，运行 tools/ci_audit.py 和框架 scripts/porting-record.py check。保留来源和许可，私有输入、签名材料、构建产物及个人调试日志留在本地。
