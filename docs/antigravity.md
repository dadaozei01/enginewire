# Antigravity 配置

要让 Antigravity 每次新开会话都能像 Codex 一样“发项目路径、资产路径或编辑器截图就直接调用 EngineWire”，需要配齐以下三项：

1. 全局 MCP 配置：`~/.gemini/config/mcp_config.json`
2. 全局常驻规则：`~/.gemini/config/GEMINI.md`
3. 全局技能：`~/.agents/skills/ue-ai-bridge-protocol/SKILL.md`

> 如果你是新电脑上的 Antigravity 正在阅读本页：按顺序检查并补齐下面三项，已有文件时只合并或追加，不要覆盖用户原有配置；不要打印或提交任何令牌。

## 1. 配置全局 MCP（`~/.gemini/config/mcp_config.json`）

推荐使用本仓库的多工程自动发现 stdio Bridge（`scripts/enginewire-bridge.cjs`，需要 Node 18+）。无需写死端口或令牌，Native MCP 端口顺延（如 `3000 -> 3001`）或多开工程时可自动发现与切换。

将路径替换为本机仓库的实际绝对路径（Windows 路径建议用正斜杠 `/`）：

```json
{
  "mcpServers": {
    "unreal-engine": {
      "command": "node",
      "args": [
        "D:/tools/enginewire/scripts/enginewire-bridge.cjs"
      ]
    }
  }
}
```

- 如果系统 PATH 里找不到 `node`，将 `"command"` 改为 `node` 的完整绝对路径（如 Windows `C:/Program Files/nodejs/node.exe`，Mac `/opt/homebrew/bin/node`）。
- 如果 `~/.gemini/config/mcp_config.json` 已存在其他服务，合并到同一个 `"mcpServers"` 对象中，保留原有项。

## 2. 配置全局常驻规则（`~/.gemini/config/GEMINI.md`）

Antigravity 默认将 `mcp_config.json` 中的服务作为**懒加载（Lazy）MCP** 挂载在 `<mcp_servers>` 清单中，不会直接展开在常驻工具列表里。为了防止新会话误判为未挂载，建议在 `~/.gemini/config/GEMINI.md` 中加入以下常驻规则（文件已存在时追加章节即可）：

```markdown
# Global Rules

## Unreal Engine (EngineWire MCP) 默认工作流
- 本机 Antigravity 已在全局配置中挂载懒加载 MCP 服务 `unreal-engine`（工具名 `unreal`，位于 `<mcp_servers>` 懒加载清单中），不要因为不在常驻工具列表里而误判为未挂载。
- 只要用户提到 UE / Unreal Engine / 蓝图 / 材质 / 关卡 / 资产修改，或发送 UE 项目路径、资产路径、编辑器截图：
  1. 自动加载并遵循 `ue-ai-bridge-protocol` 技能（`~/.agents/skills/ue-ai-bridge-protocol/SKILL.md`）。
  2. 优先通过 `call_mcp_tool` 调用 `ServerName="unreal-engine"`、`ToolName="unreal"`（严格按 `search` → `describe` → `execute` 流程操作）。
  3. 修改前先只读核对 `.uproject`、引擎版本、编辑器 PID 与当前蓝图/资产现状；修改后按协议排版、编译、仅保存目标资产并读回验证。
```

## 3. 确认共享协议技能

确认本机已安装 `~/.agents/skills/ue-ai-bridge-protocol/SKILL.md`。如果尚未安装，从 [ue-ai-bridge-protocol](https://github.com/dadaozei01/ue-ai-bridge-protocol) 获取对应技能目录并放到 `~/.agents/skills/ue-ai-bridge-protocol/`。

## 4. 生效与只读验证

1. 先打开 UE 编辑器，确认 EngineWire 的 Native MCP Server 已启动（状态显示 `MCP :3000` 或顺延端口）。
2. 新开一个 Antigravity 对话（如刚修改 `mcp_config.json`，必要时重启 Antigravity 让 MCP 重新加载）。
3. 在新会话中通过 `call_mcp_tool` 调用 `ServerName="unreal-engine"`、`ToolName="unreal"` 执行一次只读 `search`（例如查询当前工程或蓝图能力），确认连通且无报错即可正常使用。

## 蓝图排版

新增节点与连线同批提交。局部整理用 `arrange_nodes` 保留未选锚点，批量插入可在受影响区域腾位。按 [蓝图排版与验收](agent-guide.md#蓝图排版与验收) 检查实际执行引脚、节点净空、连线和编译。
