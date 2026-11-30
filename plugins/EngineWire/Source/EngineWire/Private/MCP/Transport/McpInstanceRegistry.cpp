#include "MCP/Transport/McpInstanceRegistry.h"

#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/App.h"
#include "Misc/DateTime.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <Windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

namespace EngineWire
{
namespace
{
	int64 GetCurrentProcessStartTimeUnixMs()
	{
#if PLATFORM_WINDOWS
		FILETIME CreationTime{};
		FILETIME ExitTime{};
		FILETIME KernelTime{};
		FILETIME UserTime{};
		if (GetProcessTimes(GetCurrentProcess(), &CreationTime, &ExitTime, &KernelTime, &UserTime))
		{
			ULARGE_INTEGER Large{};
			Large.LowPart = CreationTime.dwLowDateTime;
			Large.HighPart = CreationTime.dwHighDateTime;
			// FILETIME is 100-ns intervals since 1601-01-01; Unix epoch offset is 11644473600 seconds.
			constexpr uint64 EpochDiff100Ns = 116444736000000000ULL;
			if (Large.QuadPart >= EpochDiff100Ns)
			{
				return static_cast<int64>((Large.QuadPart - EpochDiff100Ns) / 10000ULL);
			}
		}
#endif
		return FDateTime::UtcNow().ToUnixTimestamp() * 1000LL;
	}

	FString GetGlobalInstancesDir()
	{
#if PLATFORM_WINDOWS
		const FString LocalAppData = FPlatformMisc::GetEnvironmentVariable(TEXT("LOCALAPPDATA"));
		if (!LocalAppData.IsEmpty())
		{
			return FPaths::ConvertRelativePathToFull(FPaths::Combine(LocalAppData, TEXT("EngineWire"), TEXT("instances")));
		}
#endif
		const FString UserSettingsDir = FPlatformProcess::UserSettingsDir();
		if (!UserSettingsDir.IsEmpty())
		{
			return FPaths::ConvertRelativePathToFull(FPaths::Combine(UserSettingsDir, TEXT("EngineWire"), TEXT("instances")));
		}
		return FString();
	}

	bool WriteAtomicJsonFile(const FString& Directory, const FString& FileName, const FString& JsonContent, FString& OutFinalPath)
	{
		if (Directory.IsEmpty() || FileName.IsEmpty())
		{
			return false;
		}
		IFileManager& FileManager = IFileManager::Get();
		if (!FileManager.MakeDirectory(*Directory, true))
		{
			return false;
		}
		const FString FinalPath = FPaths::Combine(Directory, FileName);
		const FString TempPath = FinalPath + TEXT(".tmp");
		if (!FFileHelper::SaveStringToFile(JsonContent, *TempPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			return false;
		}
		if (!FileManager.Move(*FinalPath, *TempPath, /*bReplace=*/true, /*bEvenIfReadOnly=*/true))
		{
			FileManager.Delete(*TempPath, false, true, true);
			return false;
		}
		OutFinalPath = FinalPath;
		return true;
	}
} // namespace

TArray<FString> WriteMcpInstanceFiles(const FMcpInstanceMetadata& Metadata)
{
	TArray<FString> WrittenPaths;
	if (Metadata.ListenPort <= 0)
	{
		return WrittenPaths;
	}

	const uint32 Pid = FPlatformProcess::GetCurrentProcessId();
	const int64 ProcessStartMs = GetCurrentProcessStartTimeUnixMs();
	const FString StartedAtIso = FDateTime::UtcNow().ToIso8601();

	FString ProjectFilePath = FPaths::GetProjectFilePath();
	if (!ProjectFilePath.IsEmpty())
	{
		ProjectFilePath = FPaths::ConvertRelativePathToFull(ProjectFilePath);
	}
	const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	const FString SavedMcpDir = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("MCP")));
	const FString ProjectName = FApp::GetProjectName();
	const FString EngineVersion = FEngineVersion::Current().ToString();
	const FString HostForUrl = Metadata.ListenHost.Contains(TEXT(":"))
		? FString::Printf(TEXT("[%s]"), *Metadata.ListenHost)
		: Metadata.ListenHost;
	const FString Endpoint = FString::Printf(TEXT("http://%s:%d/mcp"), *HostForUrl, Metadata.ListenPort);

	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetNumberField(TEXT("schemaVersion"), 1);
	Root->SetNumberField(TEXT("pid"), static_cast<double>(Pid));
	Root->SetNumberField(TEXT("processStartTimeMs"), static_cast<double>(ProcessStartMs));
	Root->SetStringField(TEXT("startedAt"), StartedAtIso);
	Root->SetStringField(TEXT("projectName"), ProjectName);
	Root->SetStringField(TEXT("projectFilePath"), ProjectFilePath);
	Root->SetStringField(TEXT("projectDir"), ProjectDir);
	Root->SetStringField(TEXT("savedMcpDir"), SavedMcpDir);
	Root->SetStringField(TEXT("engineVersion"), EngineVersion);
	Root->SetStringField(TEXT("host"), Metadata.ListenHost);
	Root->SetNumberField(TEXT("port"), Metadata.ListenPort);
	Root->SetNumberField(TEXT("configuredPort"), Metadata.ConfiguredPort);
	Root->SetStringField(TEXT("endpoint"), Endpoint);

	FString JsonContent;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&JsonContent);
	if (!FJsonSerializer::Serialize(Root, Writer))
	{
		return WrittenPaths;
	}

	const FString FileName = FString::Printf(TEXT("instance-%u.json"), Pid);
	FString ProjectInstancePath;
	if (WriteAtomicJsonFile(SavedMcpDir, FileName, JsonContent, ProjectInstancePath))
	{
		WrittenPaths.Add(ProjectInstancePath);
	}

	const FString GlobalDir = GetGlobalInstancesDir();
	if (!GlobalDir.IsEmpty() && !GlobalDir.Equals(SavedMcpDir, ESearchCase::IgnoreCase))
	{
		FString GlobalInstancePath;
		if (WriteAtomicJsonFile(GlobalDir, FileName, JsonContent, GlobalInstancePath))
		{
			WrittenPaths.Add(GlobalInstancePath);
		}
	}

	return WrittenPaths;
}

void RemoveMcpInstanceFiles(TArray<FString>& InstanceFiles)
{
	IFileManager& FileManager = IFileManager::Get();
	for (const FString& Path : InstanceFiles)
	{
		if (!Path.IsEmpty())
		{
			FileManager.Delete(*Path, false, true, true);
		}
	}
	InstanceFiles.Empty();
}
} // namespace EngineWire
