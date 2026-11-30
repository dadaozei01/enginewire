# Codex 配置

## 推荐：多工程自动发现 Bridge（免改端口）

Native MCP HTTP 端口被占用时会自动向后顺延（例如 `3000 -> 3001`），并将本机运行实例写入 `%LOCALAPPDATA%\EngineWire\instances\instance-<PID>.json`（不含令牌）。使用本仓库的通用 stdio Bridge（需要 Node 18+），只需配置一次即可自动发现并切换多个 UE 工程：

```toml
[mcp_servers.unreal_engine]
command = "C:/Program Files/nodejs/node.exe"
args = ["D:/tools/enginewire/scripts/enginewire-bridge.cjs"]
startup_timeout_sec = 30
tool_timeout_sec = 120
```

只打开一个 UE 工程时自动连接；同时打开多个工程时，优先匹配当前工作目录，否则可通过内置工具 `enginewire_list_instances` 与 `enginewire_select_instance` 列出并切换目标工程。

## 直连固定端口 HTTP（旧方式）

原生 HTTP 本身不需要 Node。本仓库的动态请求头 helper 使用 Node 18+，从工程读取令牌，不保存副本。将下列绝对路径换成实际路径：

```toml
[mcp_servers.unreal_engine]
url = "http://127.0.0.1:3000/mcp"
http_headers_helper = '"C:/Program Files/nodejs/node.exe" "D:/tools/enginewire/scripts/mcp-headers.cjs"'
startup_timeout_sec = 30
tool_timeout_sec = 120
```

不带工程参数时，helper 自动读取监听 3000 端口的 UnrealEditor 所打开工程的令牌，换工程不用改配置；要连 3000 以外的端口，设置 UE_MCP_URL。要固定某个工程，在脚本路径后加 .uproject 或工程目录，或设置 UE_PROJECT_PATH。自动识别的限制见 [Claude Code 配置](claude-code.md)。Mac 将命令内的 Node、脚本路径替换为实际绝对路径即可。helper 标准输出含认证头，仅供 MCP 客户端读取，不要在终端直接运行展示输出。

UE 先启动 Native MCP，再重启 Codex，确认 unreal 工具出现后进行只读查询。其他 Agent 配置相同 HTTP 地址和动态请求头即可；如果不支持动态请求头，使用上游匹配版本的代理，参考上游文档，不要混用旧稳定版服务端。

参考：[Codex MCP](https://developers.openai.com/codex/mcp/)、[配置参考](https://developers.openai.com/codex/config-reference/)。

## 蓝图排版

新增节点与连线同批提交。局部整理用 `arrange_nodes` 保留未选锚点，批量插入可在受影响区域腾位。按 [蓝图排版与验收](agent-guide.md#蓝图排版与验收) 检查实际执行引脚、节点净空、连线和编译。
