# 下次大更新待办

2026-12-17 重置并记录。

1. **支持直接删除世界大纲（World Outliner）空文件夹**：当前 EngineWire（及 UE 5.8 官方 MCP / Python API）均未提供删除大纲文件夹的接口，仅支持 set_folder 归类或移动 Actor，已有的删目录接口仅针对 Content Browser 资产目录。下次更新可在 Actor / Level 相关 handler 中基于 FActorFolders::Get().DeleteFolder(...) 新增删除大纲空文件夹的能力（支持指定路径删除或清理空文件夹，并做好编辑器事务/Undo 与 World Partition 下 UActorFolder 场景兼容）。
