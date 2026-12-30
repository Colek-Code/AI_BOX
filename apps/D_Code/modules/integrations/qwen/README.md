# Qwen 接入

本模块使用 [libqwen_access.a](lib/libqwen_access.a)，集成千问 RTOS C SDK v1.3.1，适配杰理 AC791N SDK 1.2.14、pi32v2/r3。
普通编译直接链接；公开接口与归档由 [binding](lib/libqwen_access.binding.json) 绑定。

## 配置

在 [qwen_config.h](../../../config/qwen_config.h) 设置接入模式、半托管激活码来源、全托管设备名及对话参数。
修改公开选项后重新编译主固件，接入库保持同一份；库内接入配置变更需使用对应的新库。

| 选项 | 用途 |
| --- | --- |
| 全托管 | [联系销售确认 AppId 的云端模型配置与 License 资格](../../../../../README.md#服务开通)。设备以唯一名称注册或恢复本机证书，直接向阿里申请 Token，无需设备端模型 Key。 |
| 半托管 | 默认模式。[联系销售开通会话资格](../../../../../README.md#服务开通) 后，接入库结合 16 位激活码与本机 NorFlash UUID 固定生成设备名并经拓达获取会话 Token。 |
| UI / FACTORY / STATIC / PROGRAMMER | 半托管激活码来源（界面输入、厂测 VM、库内常量、烧录 Flash 记录），读取失败不跨来源回退。 |
| 出厂名 / MAC / 固定名 | 仅全托管生效，用于选择全托管设备身份；半托管忽略这些选项。 |

## 半托管一机一码与迁移

半托管模式下，接入库直接读取本机 16 字节 NorFlash UUID，将 16 字节 ASCII 激活码与 16 字节原序二进制 UUID 连续拼接为 32 字节（无分隔符、无结尾零），固定派生设备名为 `YT_` 加 SHA-256 摘要前 6 字节的 12 位大写十六进制（共 15 字符）。UUID 无效（空指针、全零或全 `FF`）时停止派生，不回退到出厂名、MAC 或固定名。

旧半托管板切换至新命名规则前，需先由服务端解绑旧注册并清空相关 VM 凭据后再重新激活。若本地 VM16/VM33 归属与当前派生身份不匹配，固件保留现场并报告 `QWEN_ACT_ERROR_CREDENTIAL_MISMATCH`，不自动擦除凭据。

## 出厂身份

平台校验 Flash 原始记录的长度和 CRC，库解析业务字段。Flash 记录读取适配 16 MB GC9307/HYN 板。

| 记录 | 行为 |
| --- | --- |
| 16 字符激活码 | 半托管取激活码派生 `YT_` 设备名；全托管启用出厂名时沿用 MAC／固定名策略。 |
| `Q1\|<16字符激活码>\|<设备名>` | 半托管仅校验格式并取激活码，忽略第三字段；全托管启用出厂名时使用该设备名（1～32 个字母、数字、下划线或连字符）。 |
| 缺失、损坏或未知格式 | 返回身份或读取错误，停止依赖该记录的接入。 |

仅半托管使用 PROGRAMMER 来源，或全托管启用出厂设备名时，PC 下载读取可选的 `cpu/wl82/tools/activation-code.txt`；存在时校验并写入，缺失时不追加写码。
一拖八业务记录可用 `apps/D_Code/tools/prepare_factory_records.ps1` 准备，再交原厂工具转换、部署。

## 接口

- `qwen_access_configure_product()`：产品配置装配入口。
- `qwen_access_configure(options, hooks)`：复制配置和回调，只允许一次成功初始化。
- `qwen_access_get_device_name(out, capacity)`：复制已准备的设备名，不触发 Flash 或网络操作。
- `qwen_access_identity_error()`：查询身份准备结果。

完整签名与返回合同见 [qwen_access.h](qwen_access.h)。认证、缓存和清理由 Qwen 工作任务驱动，
会话与音频使用服务接口。切换固件模式不会迁移云端同名设备。
