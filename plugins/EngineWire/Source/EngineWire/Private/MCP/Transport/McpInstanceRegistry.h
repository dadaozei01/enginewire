#pragma once

#include "CoreMinimal.h"

namespace EngineWire
{
	struct FMcpInstanceMetadata
	{
		FString ListenHost;
		int32 ListenPort = 0;
		int32 ConfiguredPort = 0;
	};

	/**
	 * Writes atomic per-PID instance discovery files (project Saved/MCP and user-level
	 * EngineWire/instances) containing non-sensitive connection metadata (never tokens).
	 * Returns the list of file paths created so the caller can remove them on shutdown.
	 */
	TArray<FString> WriteMcpInstanceFiles(const FMcpInstanceMetadata& Metadata);

	/** Removes instance discovery files previously returned by WriteMcpInstanceFiles. */
	void RemoveMcpInstanceFiles(TArray<FString>& InstanceFiles);
}
