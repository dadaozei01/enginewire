#include "Domains/MaterialAuthoring/McpMatPrivate.h"

#include "Core/Requests/McpResponseCaptureRegistry.h"
#include "Foundation/BridgeHelpers/Responses/McpJsonFields.h"
#include "Domains/MaterialAuthoring/McpMatBatchSteps.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Misc/PackageName.h"

// build_material_graph: one call that adds a material's nodes, wires them and
// sets its properties. A small gradient used to cost a describe + execute pair
// (and a consent nonce) per node and per wire. The batch runs the SAME
// single-step handlers in-process with their replies captured, so every step
// keeps its own checks. It stops at the first failing step; the steps before
// it stay applied and their node ids come back so the caller can go on.
namespace McpMaterialAuthoringHandlers
{
namespace
{
constexpr int32 MaxMaterialBatchSteps = 200;
constexpr int32 AutoRows = 5;

// Auto-placed nodes fill columns left of everything the graph already holds,
// the first created furthest left: material graphs flow right, into the output.
// Within a column each node sits below the last by that node's reported height
// (a vector parameter's swatch makes it ~320 tall, so a fixed pitch stacked them).
float AutoOriginX(UMaterial* Material, UMaterialFunction* Function)
{
  float Leftmost = 0.0f;
  auto Visit = [&Leftmost](UMaterialExpression* Expr) {
    if (Expr) {
      Leftmost = FMath::Min(Leftmost, static_cast<float>(Expr->MaterialExpressionEditorX));
    }
  };
  if (Material) {
    for (UMaterialExpression* Expr : MCP_GET_MATERIAL_EXPRESSIONS(Material)) { Visit(Expr); }
  } else if (Function) {
    for (UMaterialExpression* Expr : MCP_GET_FUNCTION_EXPRESSIONS(Function)) { Visit(Expr); }
  }
  return Leftmost - 320.0f;
}

int32 SnapToGrid16(float Value)
{
  return FMath::RoundToInt(Value / 16.0f) * 16;
}

// Topological DAG auto-layout for auto-placed material expressions (case 07):
// assigns columns by longest-path depth from Material Main outputs / FunctionOutputs (right-to-left)
// so every wire flows strictly left-to-right (0 same-column foldbacks, 0 backward wires), then orders
// each column by downstream consumer pin barycenter to keep branches (e.g. Emissive vs Opacity) cleanly separated.
int32 LayoutAutoPlacedMaterialNodes(UMaterial* Material, UMaterialFunction* Function, const TSet<FString>& AutoPlacedIds)
{
  if (AutoPlacedIds.Num() == 0) {
    return 0;
  }

  TArray<UMaterialExpression*> AllExprs;
  if (Material) {
    for (UMaterialExpression* Expr : MCP_GET_MATERIAL_EXPRESSIONS(Material)) {
      if (Expr) { AllExprs.Add(Expr); }
    }
  } else if (Function) {
    for (UMaterialExpression* Expr : MCP_GET_FUNCTION_EXPRESSIONS(Function)) {
      if (Expr) { AllExprs.Add(Expr); }
    }
  }

  TArray<UMaterialExpression*> AutoExprs;
  TSet<UMaterialExpression*> AutoSet;
  TArray<UMaterialExpression*> FixedExprs;
  for (UMaterialExpression* Expr : AllExprs) {
    if (AutoPlacedIds.Contains(MCP_NODE_ID(Expr))) {
      AutoExprs.Add(Expr);
      AutoSet.Add(Expr);
    } else {
      FixedExprs.Add(Expr);
    }
  }
  if (AutoExprs.Num() == 0) {
    return 0;
  }

  TMap<UMaterialExpression*, int32> AutoIndex;
  for (int32 i = 0; i < AutoExprs.Num(); ++i) {
    AutoIndex.Add(AutoExprs[i], i);
  }

  // Record canonical Main output pin order so branches stay ordered like UE's Main Material node.
  TMap<UMaterialExpression*, int32> MainPinRank;
  if (Material) {
    static const EMaterialProperty OrderedProps[] = {
      MP_BaseColor, MP_Metallic, MP_Specular, MP_Roughness, MP_Anisotropy,
      MP_EmissiveColor, MP_Opacity, MP_OpacityMask, MP_Normal, MP_Tangent,
      MP_WorldPositionOffset, MP_SubsurfaceColor, MP_AmbientOcclusion,
      MP_Refraction, MP_PixelDepthOffset
    };
    for (int32 Rank = 0; Rank < UE_ARRAY_COUNT(OrderedProps); ++Rank) {
      FExpressionInput* MainInput = Material->GetExpressionInputForProperty(OrderedProps[Rank]);
      if (MainInput && MainInput->Expression && !MainPinRank.Contains(MainInput->Expression)) {
        MainPinRank.Add(MainInput->Expression, Rank);
      }
    }
  }

  // Build Producer -> Consumers adjacency within AutoExprs, plus track fixed consumers for incremental edits.
  const int32 N = AutoExprs.Num();
  TArray<TArray<TPair<int32, int32>>> OutAuto; // (ConsumerIdx, InputPinIdx)
  OutAuto.SetNum(N);
  TArray<TArray<UMaterialExpression*>> OutFixed;
  OutFixed.SetNum(N);

  auto VisitInputs = [](UMaterialExpression* Consumer, TFunctionRef<void(UMaterialExpression*, int32)> Callback) {
    for (int32 PinIdx = 0; ; ++PinIdx) {
      FExpressionInput* Input = Consumer->GetInput(PinIdx);
      if (!Input) {
        break;
      }
      if (Input->Expression) {
        Callback(Input->Expression, PinIdx);
      }
    }
  };

  for (int32 ConsumerIdx = 0; ConsumerIdx < N; ++ConsumerIdx) {
    VisitInputs(AutoExprs[ConsumerIdx], [&](UMaterialExpression* Prod, int32 PinIdx) {
      if (const int32* ProdIdx = AutoIndex.Find(Prod)) {
        if (*ProdIdx != ConsumerIdx) {
          OutAuto[*ProdIdx].Emplace(ConsumerIdx, PinIdx);
        }
      }
    });
  }
  for (UMaterialExpression* Fixed : FixedExprs) {
    VisitInputs(Fixed, [&](UMaterialExpression* Prod, int32 /*PinIdx*/) {
      if (const int32* ProdIdx = AutoIndex.Find(Prod)) {
        OutFixed[*ProdIdx].AddUnique(Fixed);
      }
    });
  }

  // 1. Longest-path depth from sinks (Depth = 1 sits directly left of Main / consumer).
  TArray<int32> Depth;
  Depth.Init(1, N);
  for (int32 Pass = 0; Pass < N; ++Pass) {
    bool bChanged = false;
    for (int32 u = 0; u < N; ++u) {
      for (const TPair<int32, int32>& Edge : OutAuto[u]) {
        const int32 v = Edge.Key;
        if (Depth[u] < Depth[v] + 1) {
          Depth[u] = Depth[v] + 1;
          bChanged = true;
        }
      }
    }
    if (!bChanged) {
      break;
    }
  }

  int32 MaxDepth = 1;
  TArray<float> Widths;
  TArray<float> Heights;
  Widths.SetNum(N);
  Heights.SetNum(N);
  for (int32 i = 0; i < N; ++i) {
    MaxDepth = FMath::Max(MaxDepth, Depth[i]);
    EstimateMaterialNodeExtent(AutoExprs[i], Widths[i], Heights[i]);
  }

  // Group indices by column (1 = rightmost, MaxDepth = leftmost).
  TArray<TArray<int32>> Columns;
  Columns.SetNum(MaxDepth + 1);
  for (int32 i = 0; i < N; ++i) {
    Columns[Depth[i]].Add(i);
  }

  // Determine right edge anchor: left of any fixed consumers fed by this batch, or left of Main (X=0).
  float RightAnchorX = -160.0f;
  float BaseAnchorY = -200.0f;
  bool bAnchoredToFixed = false;
  float MinFixedConsumerX = TNumericLimits<float>::Max();
  float SumFixedConsumerY = 0.0f;
  int32 FixedConsumerCount = 0;
  for (int32 i = 0; i < N; ++i) {
    for (UMaterialExpression* Fixed : OutFixed[i]) {
      MinFixedConsumerX = FMath::Min(MinFixedConsumerX, static_cast<float>(Fixed->MaterialExpressionEditorX));
      SumFixedConsumerY += static_cast<float>(Fixed->MaterialExpressionEditorY);
      ++FixedConsumerCount;
    }
  }
  if (FixedConsumerCount > 0) {
    RightAnchorX = MinFixedConsumerX - 140.0f;
    BaseAnchorY = SumFixedConsumerY / static_cast<float>(FixedConsumerCount);
    bAnchoredToFixed = true;
  } else if (FixedExprs.Num() > 0) {
    // Unrelated fixed expressions exist: place this batch cleanly to their left.
    float LeftmostFixed = 0.0f;
    for (UMaterialExpression* Fixed : FixedExprs) {
      LeftmostFixed = FMath::Min(LeftmostFixed, static_cast<float>(Fixed->MaterialExpressionEditorX));
    }
    RightAnchorX = LeftmostFixed - 180.0f;
  }

  // 2. Compute column X coordinates from right (Col 1) to left (Col MaxDepth).
  constexpr float ColumnGap = 144.0f;
  constexpr float RowGap = 56.0f;
  TArray<float> ColumnX;
  ColumnX.Init(0.0f, MaxDepth + 1);
  float CursorRightX = RightAnchorX;
  for (int32 Col = 1; Col <= MaxDepth; ++Col) {
    float ColMaxW = 200.0f;
    for (int32 Idx : Columns[Col]) {
      ColMaxW = FMath::Max(ColMaxW, Widths[Idx]);
    }
    ColumnX[Col] = static_cast<float>(SnapToGrid16(CursorRightX - ColMaxW));
    CursorRightX = ColumnX[Col] - ColumnGap;
  }

  // 3. Order and place Y column-by-column from right (Col 1) to left (Col MaxDepth) using barycenter.
  TArray<float> NodeY;
  NodeY.Init(0.0f, N);
  TArray<bool> PlacedY;
  PlacedY.Init(false, N);

  for (int32 Col = 1; Col <= MaxDepth; ++Col) {
    TArray<int32>& Bucket = Columns[Col];
    if (Bucket.Num() == 0) {
      continue;
    }
    TMap<int32, float> DesiredY;
    for (int32 u : Bucket) {
      float SumY = 0.0f;
      int32 Weight = 0;
      for (const TPair<int32, int32>& Edge : OutAuto[u]) {
        const int32 v = Edge.Key;
        if (PlacedY[v]) {
          // Bias slightly by target input pin index so upper input pins sort above lower input pins.
          SumY += NodeY[v] + 36.0f + Edge.Value * 26.0f;
          ++Weight;
        }
      }
      for (UMaterialExpression* Fixed : OutFixed[u]) {
        SumY += static_cast<float>(Fixed->MaterialExpressionEditorY);
        ++Weight;
      }
      if (Weight > 0) {
        DesiredY.Add(u, SumY / static_cast<float>(Weight));
      } else if (const int32* Rank = MainPinRank.Find(AutoExprs[u])) {
        DesiredY.Add(u, -240.0f + (*Rank) * 140.0f);
      } else {
        DesiredY.Add(u, bAnchoredToFixed ? BaseAnchorY : (-240.0f + u * 80.0f));
      }
    }

    Bucket.Sort([&](int32 A, int32 B) {
      const float YA = DesiredY.FindRef(A);
      const float YB = DesiredY.FindRef(B);
      if (!FMath::IsNearlyEqual(YA, YB, 0.5f)) {
        return YA < YB;
      }
      return A < B;
    });

    // Stack nodes in sorted order near their desired Y while strictly preventing vertical overlap.
    float MinAllowedY = -TNumericLimits<float>::Max();
    for (int32 u : Bucket) {
      float TargetTop = DesiredY.FindRef(u) - Heights[u] * 0.35f;
      if (TargetTop < MinAllowedY) {
        TargetTop = MinAllowedY;
      }
      const int32 SnappedY = SnapToGrid16(TargetTop);
      NodeY[u] = static_cast<float>(SnappedY);
      PlacedY[u] = true;
      MinAllowedY = NodeY[u] + Heights[u] + RowGap;
    }
  }

  // Apply final coordinates to expressions (and sync EdGraphNode if open in editor).
  int32 MovedCount = 0;
  for (int32 i = 0; i < N; ++i) {
    UMaterialExpression* Expr = AutoExprs[i];
    const int32 NewX = SnapToGrid16(ColumnX[Depth[i]]);
    const int32 NewY = SnapToGrid16(NodeY[i]);
    if (Expr->MaterialExpressionEditorX != NewX || Expr->MaterialExpressionEditorY != NewY) {
      Expr->Modify();
      Expr->MaterialExpressionEditorX = NewX;
      Expr->MaterialExpressionEditorY = NewY;
      if (Expr->GraphNode) {
        Expr->GraphNode->Modify();
        Expr->GraphNode->NodePosX = NewX;
        Expr->GraphNode->NodePosY = NewY;
      }
      ++MovedCount;
    }
  }
  return MovedCount;
}
} // namespace

bool HandleBuildMaterialGraph(UEngineWireSubsystem* Bridge, const FString& RequestId, const TSharedPtr<FJsonObject>& Payload,
                              TSharedPtr<FMcpBridgeWebSocket> Socket, TFunctionRef<void(const FString&, const TSharedPtr<FJsonObject>&)> RunStep)
{
  const TArray<TSharedPtr<FJsonValue>>* Steps = nullptr;
  if (!Payload->TryGetArrayField(TEXT("operations"), Steps) || Steps->Num() == 0 || Steps->Num() > MaxMaterialBatchSteps) {
    Bridge->SendAutomationError(Socket, RequestId, FString::Printf(
        TEXT("build_material_graph needs `operations`: 1-%d steps, each {edit, ...that edit's params}, optionally `id` "
             "to name a created node for later steps as \"$id\"."), MaxMaterialBatchSteps), TEXT("INVALID_OPERATIONS"));
    return true;
  }
  LOAD_MATERIAL_OR_FUNCTION_OR_RETURN();
  Payload->SetStringField(TEXT("assetPath"), AssetPath);
  // Every edit and "$id" is checked before a step runs: a misspelled id at step 10 left steps 0-9 applied.
  const TArray<TSharedPtr<FJsonValue>> Problems = CheckMaterialBatch(Payload, *Steps);
  if (Problems.Num() > 0 || GetJsonBoolField(Payload, TEXT("dryRun"), false)) {
    return AnswerMaterialBatchCheck(Bridge, RequestId, Socket, *Steps, Problems, GetJsonBoolField(Payload, TEXT("dryRun"), false));
  }

  int32 AutoTotal = 0;
  for (const TSharedPtr<FJsonValue>& Value : *Steps) {
    const TSharedPtr<FJsonObject>* Step = nullptr;
    FString Edit;
    if (Value.IsValid() && Value->TryGetObject(Step) && (*Step)->TryGetStringField(TEXT("edit"), Edit) && CreatesNode(Edit) && !HasPosition(*Step)) {
      ++AutoTotal;
    }
  }
  const int32 AutoColumns = FMath::DivideAndRoundUp(AutoTotal, AutoRows);
  const float OriginX = AutoOriginX(Material, Function);

  FMcpResponseCaptureRegistry& Capture = FMcpResponseCaptureRegistry::Get();
  TMap<FString, FString> Aliases;
  TSet<FString> AutoPlacedIds;
  TSharedPtr<FJsonObject> NodeIds = MakeShared<FJsonObject>();
  TArray<TSharedPtr<FJsonValue>> Results;
  int32 AutoPlaced = 0;
  double CursorY = 0.0;
  for (int32 Index = 0; Index < Steps->Num(); ++Index) {
    TSharedPtr<FJsonObject> Entry = McpHandlerUtils::CreateResultObject();
    Entry->SetNumberField(TEXT("index"), Index);
    Results.Add(MakeShared<FJsonValueObject>(Entry));
    const TSharedPtr<FJsonObject>* StepPtr = nullptr;
    FString Edit, Alias, Error, ErrorCode = TEXT("INVALID_OPERATION");
    if (!(*Steps)[Index].IsValid() || !(*Steps)[Index]->TryGetObject(StepPtr) ||
        !(*StepPtr)->TryGetStringField(TEXT("edit"), Edit) ||
        !IsBatchableMaterialEdit(Edit = McpMaterialBatchStepEdit(Edit, *StepPtr))) {
      Error = DescribeUnbatchableMaterialEdit(Edit);
    } else {
      Entry->SetStringField(TEXT("edit"), Edit);
      if ((*StepPtr)->TryGetStringField(TEXT("id"), Alias)) {
        Entry->SetStringField(TEXT("id"), Alias);
      }
      const TSharedPtr<FJsonObject> StepPayload = BuildStepPayload(Payload, *StepPtr, Edit);
      const bool bAutoPlaced = CreatesNode(Edit) && !HasPosition(*StepPtr);
      if (bAutoPlaced) {
        const int32 Slot = AutoPlaced++;
        CursorY = Slot % AutoRows == 0 ? -440.0 : CursorY;
        StepPayload->SetNumberField(TEXT("x"), OriginX - (AutoColumns - 1 - Slot / AutoRows) * 400.0f);
        StepPayload->SetNumberField(TEXT("y"), CursorY);
      }
      if (ResolveAliases(Aliases, StepPayload, Error)) {
        const FString StepId = FString::Printf(TEXT("%s#step%d"), *RequestId, Index);
        Capture.Begin(StepId);
        RunStep(StepId, StepPayload);
        const FMcpCapturedResponse Reply = Capture.End(StepId);
        FString NodeId, Warning;
        if (Reply.Result.IsValid() && Reply.Result->TryGetStringField(TEXT("nodeId"), NodeId)) {
          Entry->SetStringField(TEXT("nodeId"), NodeId);
          if (bAutoPlaced) {
            AutoPlacedIds.Add(NodeId);
          }
        }
        if (Reply.Result.IsValid() && Reply.Result->TryGetStringField(TEXT("placementWarning"), Warning)) {
          Entry->SetStringField(TEXT("placementWarning"), Warning);
        }
        double Height = 0.0;
        if (bAutoPlaced && Reply.Result.IsValid()) {
          Reply.Result->TryGetNumberField(TEXT("estimatedHeight"), Height);
        }
        CursorY += FMath::Max(Height, 64.0) + 48.0;
        if (!Reply.bSuccess) {
          Error = Reply.bCaptured ? Reply.Message : FString(TEXT("the step sent no reply"));
          ErrorCode = Reply.ErrorCode.IsEmpty() ? TEXT("STEP_FAILED") : Reply.ErrorCode;
        } else if (!Alias.IsEmpty() && !NodeId.IsEmpty()) {
          Aliases.Add(Alias, NodeId);
          NodeIds->SetStringField(Alias, NodeId);
        }
      }
    }
    Entry->SetBoolField(TEXT("success"), Error.IsEmpty());
    if (!Error.IsEmpty()) {
      Entry->SetStringField(TEXT("error"), Error);
      // The steps before it were applied without a recompile of their own (the batch compiles once, at its end): compile what is there.
      if (Index > 0) { McpFinishMaterialEdit(RequestId, HostOuter); }
      TSharedPtr<FJsonObject> Data = McpHandlerUtils::CreateResultObject();
      Data->SetArrayField(TEXT("results"), Results);
      Data->SetObjectField(TEXT("nodeIds"), NodeIds);
      Data->SetNumberField(TEXT("succeeded"), Index);
      Data->SetNumberField(TEXT("failedIndex"), Index);
      Error.RemoveFromEnd(TEXT("."));
      Bridge->SendAutomationResponse(Socket, RequestId, false, FString::Printf(
          TEXT("build_material_graph stopped at operations[%d] (%s): %s. %s"),
          Index, Edit.IsEmpty() ? TEXT("no edit") : *Edit, *Error,
          Index == 0 ? TEXT("Nothing was applied.")
                     : *FString::Printf(TEXT("The %d step(s) before it were applied; their node ids are in nodeIds."), Index)),
          Data, ErrorCode);
      return true;
    }
  }

  // Auto-layout all auto-placed expressions by their wired DAG topology before compiling & saving (case 07).
  const int32 LayoutMoved = LayoutAutoPlacedMaterialNodes(Material, Function, AutoPlacedIds);
  if (LayoutMoved > 0 && HostOuter) {
    HostOuter->MarkPackageDirty();
  }

  // A step's own recompile logged the half-built graph ("missing input 11 (OB)" before the connect
  // feeding it) and the receipt showed that as current. Steps now leave the recompile to the compile
  // below (McpFinishMaterialEdit); this forgets what any other compile of the material logged meanwhile.
  // The compile below is the verdict, and it logs again if the material still fails. The engine names the asset in that line by the file it is
  // saved in ("[AssetLog] ...\Content\Dir\M_X.uasset: Failed to compile Material ...") and by its
  // object path only while no file exists, so both are matched: the object path alone left every
  // line of a saved material on the receipt, in warnings and in engineWarnings.
  const FString PackageName = FPackageName::ObjectPathToPackageName(AssetPath);
  const FString FileName = FPackageName::GetShortName(*PackageName) + FPackageName::GetAssetPackageExtension();
  Bridge->ForgetCapturedMessages([&PackageName, &FileName](const FString& Line) {
    return Line.StartsWith(TEXT("[LogMaterial]")) && (Line.Contains(PackageName)
        || Line.Contains(TEXT("\\") + FileName) || Line.Contains(TEXT("/") + FileName));
  });

  // One recompile and save for the whole graph, through compile_material itself.
  TSharedPtr<FJsonObject> Compile = MakeShared<FJsonObject>();
  Compile->SetStringField(TEXT("subAction"), TEXT("compile_material"));
  Compile->SetStringField(TEXT("assetPath"), AssetPath);
  const FString CompileId = RequestId + TEXT("#compile");
  Capture.Begin(CompileId);
  RunStep(CompileId, Compile);
  const FMcpCapturedResponse Compiled = Capture.End(CompileId);
  bool bSaved = false;
  bool bCompiles = Compiled.bSuccess;
  const TArray<TSharedPtr<FJsonValue>>* CompileErrors = nullptr;
  if (Compiled.Result.IsValid()) {
    Compiled.Result->TryGetBoolField(TEXT("saved"), bSaved);
    Compiled.Result->TryGetBoolField(TEXT("compiled"), bCompiles);
    Compiled.Result->TryGetArrayField(TEXT("compileErrors"), CompileErrors);
  }

  TSharedPtr<FJsonObject> Result = McpHandlerUtils::CreateResultObject();
  // Named so the receipt carries the material as its handle and change; it listed neither.
  Result->SetStringField(TEXT("assetPath"), AssetPath);
  McpSetBatchSteps(Result, Results, NodeIds);
  Result->SetNumberField(TEXT("succeeded"), Results.Num());
  Result->SetBoolField(TEXT("compiled"), bCompiles);
  if (CompileErrors) {
    Result->SetArrayField(TEXT("compileErrors"), *CompileErrors);
  }
  Result->SetBoolField(TEXT("saved"), bSaved);
  Bridge->SendAutomationResponse(Socket, RequestId, true, bCompiles
      ? FString::Printf(TEXT("Ran %d material graph operations; %s compiles%s."), Results.Num(), *AssetPath,
                        bSaved ? TEXT(" and was saved") : TEXT(", but it was NOT saved"))
      : FString::Printf(TEXT("Ran %d material graph operations. %s"), Results.Num(), *Compiled.Message),
      Result);
  return true;
}
}
