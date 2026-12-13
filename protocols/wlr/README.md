# wlr 协议 XML 副本

本目录存放 wlr-protocols 的 XML 只读副本（MIT 许可，版权声明在各文件内），
与 `protocols/treeland/` 同理：CI 镜像不保证装有 wlr-protocols 包，靠系统
路径会让相关协议在 CI 上编不出来。

## 为什么需要 wlr-output-management 的副本

`treeland-output-uuid-head-unstable-v1` 的 `get_uuid` 请求以
`zwlr_output_head_v1` 为参数，wayland-scanner 生成的接口表因此引用
`zwlr_output_head_v1_interface`。wlroots 把 wlr 协议的接口表编进
libwlroots 但不导出（符号为 local），合成器侧必须自己生成一份
private-code 才能链接。两份接口表指针不同不构成问题：libwayland 的
`wl_closure_lookup_objects` 用 `wl_interface_equal` 按接口名比较
（见 wayland 源码注释：多实例接口元数据是预期情形），head 资源
（wlroots 创建）与本副本的接口表同名即通过校验。

## 同步办法

与 wlroots 钉住版本自带的副本保持一致（wlroots 仓库 `protocol/` 目录）：

```sh
cp subprojects/wlroots/protocol/wlr-output-management-unstable-v1.xml protocols/wlr/
```

升级 wlroots 钉住版本时顺带重新同步，并确认 head 接口的 version
字段与新 wlroots 一致。
