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

// McpRuled-style swimlane + right-to-left subtree auto-layout for material expressions (case 07):
// 1. Groups exclusive producer trees by their Main Material output pin (ordered top-to-bottom like Main:
//    BaseColor -> Metallic -> Roughness -> EmissiveColor -> Opacity -> Normal -> ...), giving each
//    output branch its own clean horizontal swimlane with generous separation.
// 2. Within each branch, places inputs right-to-left directly beside their consumer's exact input pin
//    (Pin 0 spine stays horizontally straight; Pin 1+ subtrees stack compactly underneath with exact
//    bounding-box heights so VectorParameter swatches never collide).
// 3. Defers shared multi-consumer nodes (e.g. ParticleColor feeding both Emissive and Opacity) until
//    their consumers are placed, then anchors them cleanly left of their leftmost consumer at the
//    midpoint Y of their consumers' pins — eliminating long cross-branch diagonal wires.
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
  TArray<UMaterialExpression*> FixedExprs;
  for (UMaterialExpression* Expr : AllExprs) {
    if (AutoPlacedIds.Contains(MCP_NODE_ID(Expr))) {
      AutoExprs.Add(Expr);
    } else {
      FixedExprs.Add(Expr);
    }
  }
  const int32 N = AutoExprs.Num();
  if (N == 0) {
    return 0;
  }

  TMap<UMaterialExpression*, int32> AutoIndex;
  for (int32 i = 0; i < N; ++i) {
    AutoIndex.Add(AutoExprs[i], i);
  }

  // Accurate per-expression size estimates (with generous margin for Material Editor thumbnails/swatches).
  TArray<float> Widths;
  TArray<float> Heights;
  Widths.SetNum(N);
  Heights.SetNum(N);
  for (int32 i = 0; i < N; ++i) {
    EstimateMaterialNodeExtent(AutoExprs[i], Widths[i], Heights[i]);
    Widths[i] = FMath::Max(Widths[i], 208.0f);
    Heights[i] = FMath::Max(Heights[i], 72.0f);
  }

  // Pin-center Y offset from node top edge (mirrors McpRuled pin-center alignment so wires stay dead-straight):
  // Parameter expressions have a taller 2-line title bar ("Name" + "Param (...)"), shifting their first pin ~18px lower.
  auto EstimatePinOffsetY = [](const UMaterialExpression* Expr, int32 PinIdx) -> float {
    float BasePinY = 42.0f;
    if (Expr && (Expr->IsA<UMaterialExpressionVectorParameter>() ||
                 Expr->IsA<UMaterialExpressionScalarParameter>() ||
                 Expr->IsA<UMaterialExpressionStaticBoolParameter>())) {
      BasePinY = 60.0f;
    }
    return BasePinY + FMath::Max(0, PinIdx) * 24.0f;
  };

  auto VisitInputs = [](UMaterialExpression* Consumer, TFunctionRef<void(UMaterialExpression*, int32, int32)> Callback) {
    for (int32 PinIdx = 0; ; ++PinIdx) {
      FExpressionInput* Input = Consumer->GetInput(PinIdx);
      if (!Input) {
        break;
      }
      if (Input->Expression) {
        Callback(Input->Expression, PinIdx, FMath::Max(0, Input->OutputIndex));
      }
    }
  };

  // Build InAuto (ordered by consumer's input pin index) and OutAuto / OutFixed adjacency.
  struct FInputEdge { int32 Producer = INDEX_NONE; int32 ConsumerPin = 0; int32 ProducerPin = 0; };
  struct FOutputEdge { int32 Consumer = INDEX_NONE; int32 ConsumerPin = 0; int32 ProducerPin = 0; };
  TArray<TArray<FInputEdge>> InAuto;
  TArray<TArray<FOutputEdge>> OutAuto;
  TArray<TArray<UMaterialExpression*>> OutFixed;
  InAuto.SetNum(N);
  OutAuto.SetNum(N);
  OutFixed.SetNum(N);

  for (int32 ConsumerIdx = 0; ConsumerIdx < N; ++ConsumerIdx) {
    VisitInputs(AutoExprs[ConsumerIdx], [&](UMaterialExpression* Prod, int32 PinIdx, int32 ProdOutIdx) {
      if (const int32* ProdIdx = AutoIndex.Find(Prod)) {
        if (*ProdIdx != ConsumerIdx) {
          InAuto[ConsumerIdx].Add({*ProdIdx, PinIdx, ProdOutIdx});
          OutAuto[*ProdIdx].Add({ConsumerIdx, PinIdx, ProdOutIdx});
        }
      }
    });
  }
  for (UMaterialExpression* Fixed : FixedExprs) {
    VisitInputs(Fixed, [&](UMaterialExpression* Prod, int32 /*PinIdx*/, int32 /*ProdOutIdx*/) {
      if (const int32* ProdIdx = AutoIndex.Find(Prod)) {
        OutFixed[*ProdIdx].AddUnique(Fixed);
      }
    });
  }

  // Canonical Main Material output sinks (ordered top-to-bottom like UE's Main Material node) with actual Main pin Y.
  TArray<int32> Roots;
  TSet<int32> RootSet;
  TMap<int32, float> RootMainPinY;
  if (Material) {
    static const EMaterialProperty OrderedProps[] = {
      MP_BaseColor, MP_Metallic, MP_Specular, MP_Roughness, MP_Anisotropy,
      MP_EmissiveColor, MP_Opacity, MP_OpacityMask, MP_Normal, MP_Tangent,
      MP_WorldPositionOffset, MP_SubsurfaceColor, MP_AmbientOcclusion,
      MP_Refraction, MP_PixelDepthOffset
    };
    for (int32 Rank = 0; Rank < UE_ARRAY_COUNT(OrderedProps); ++Rank) {
      FExpressionInput* MainInput = Material->GetExpressionInputForProperty(OrderedProps[Rank]);
      if (MainInput && MainInput->Expression) {
        if (const int32* Idx = AutoIndex.Find(MainInput->Expression)) {
          if (!RootSet.Contains(*Idx)) {
            Roots.Add(*Idx);
            RootSet.Add(*Idx);
            // Main Material node sits at (0, 0); BaseColor pin center is around Y=+36, each pin ~24px apart.
            RootMainPinY.Add(*Idx, 36.0f + Rank * 24.0f);
          }
        }
      }
    }
  }
  // Add any remaining sinks (MaterialFunctionOutput, nodes feeding FixedExprs, or unconnected sinks).
  for (int32 i = 0; i < N; ++i) {
    if (OutAuto[i].Num() == 0 && !RootSet.Contains(i)) {
      Roots.Add(i);
      RootSet.Add(i);
    }
  }

  // Identify shared nodes (fed to >1 distinct auto consumer, or fed to both Main and an auto consumer):
  // defer them until their consumers are placed so they sit cleanly between branches without distorting one branch.
  TArray<bool> bDeferred;
  bDeferred.Init(false, N);
  for (int32 i = 0; i < N; ++i) {
    TSet<int32> DistinctConsumers;
    for (const FOutputEdge& E : OutAuto[i]) {
      DistinctConsumers.Add(E.Consumer);
    }
    if (DistinctConsumers.Num() >= 2 || (DistinctConsumers.Num() >= 1 && RootSet.Contains(i))) {
      bDeferred[i] = true;
    }
  }

  // Determine right-edge anchor: left of fixed consumers if incremental, else left of Main (X=0).
  float RightAnchorX = -176.0f;
  float StartLaneY = -128.0f;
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
    RightAnchorX = MinFixedConsumerX - 160.0f;
    StartLaneY = SumFixedConsumerY / static_cast<float>(FixedConsumerCount);
  } else if (FixedExprs.Num() > 0) {
    float LeftmostFixed = 0.0f;
    for (UMaterialExpression* Fixed : FixedExprs) {
      LeftmostFixed = FMath::Min(LeftmostFixed, static_cast<float>(Fixed->MaterialExpressionEditorX));
    }
    RightAnchorX = LeftmostFixed - 200.0f;
  }

  constexpr float HGap = 112.0f;      // Clear horizontal wire breathing room between producer and consumer
  constexpr float InputGap = 40.0f;   // Vertical gap between sibling input subtrees of one consumer
  constexpr float BranchGap = 112.0f; // Generous vertical separation between Main output swimlanes
  constexpr float NodePad = 32.0f;    // Minimum clearance for final collision guard

  TArray<FVector2D> Pos;
  Pos.Init(FVector2D::ZeroVector, N);
  TArray<bool> Placed;
  Placed.Init(false, N);

  // Measure and lay out a single exclusive producer subtree right-to-left into local offsets relative to Root.
  struct FSubtreeLayout {
    TArray<int32> Nodes;
    TArray<FVector2D> RelPos;
    FBox2D Bounds = FBox2D(ForceInit);
  };

  TFunction<void(int32, FVector2D, TSet<int32>&, FSubtreeLayout&)> BuildSubtree =
      [&](int32 Node, FVector2D At, TSet<int32>& Visited, FSubtreeLayout& Out)
  {
    Visited.Add(Node);
    Out.Nodes.Add(Node);
    Out.RelPos.Add(At);
    Out.Bounds += FBox2D(At, At + FVector2D(Widths[Node], Heights[Node]));

    // Gather exclusive, unplaced, non-deferred input producers ordered by consumer pin index (top-to-bottom).
    TArray<FInputEdge> ExclusiveInputs;
    for (const FInputEdge& In : InAuto[Node]) {
      if (!Placed[In.Producer] && !bDeferred[In.Producer] && !Visited.Contains(In.Producer)) {
        ExclusiveInputs.Add(In);
      }
    }
    if (ExclusiveInputs.Num() == 0) {
      return;
    }

    // Build each input child subtree first so we know its exact vertical extent (handles tall swatches cleanly).
    TArray<FSubtreeLayout> ChildTrees;
    ChildTrees.SetNum(ExclusiveInputs.Num());
    for (int32 k = 0; k < ExclusiveInputs.Num(); ++k) {
      BuildSubtree(ExclusiveInputs[k].Producer, FVector2D::ZeroVector, Visited, ChildTrees[k]);
    }

    // Position children 1 column left of Node by matching actual PIN CENTERS (not node top edges!):
    // - First input (Pin 0 / main spine) has its output pin center strictly level with Node's input pin center!
    // - Subsequent inputs (Pin 1+) stack cleanly below the previous child's true bottom with InputGap.
    const float ChildRightX = static_cast<float>(At.X) - HGap;
    float NextMinTopY = -TNumericLimits<float>::Max();
    for (int32 k = 0; k < ExclusiveInputs.Num(); ++k) {
      const FSubtreeLayout& Child = ChildTrees[k];
      const int32 ChildRoot = ExclusiveInputs[k].Producer;
      const float ChildRootX = ChildRightX - Widths[ChildRoot];
      const float ConsumerPinY = static_cast<float>(At.Y) + EstimatePinOffsetY(AutoExprs[Node], ExclusiveInputs[k].ConsumerPin);
      const float ProducerPinOffsetY = EstimatePinOffsetY(AutoExprs[ChildRoot], ExclusiveInputs[k].ProducerPin);
      float DesiredRootY = ConsumerPinY - ProducerPinOffsetY;
      const float DesiredMinY = DesiredRootY + static_cast<float>(Child.Bounds.Min.Y);
      if (DesiredMinY < NextMinTopY) {
        DesiredRootY += (NextMinTopY - DesiredMinY);
      }
      const FVector2D Shift(ChildRootX, DesiredRootY);
      for (int32 m = 0; m < Child.Nodes.Num(); ++m) {
        const FVector2D NodePos = Child.RelPos[m] + Shift;
        Out.Nodes.Add(Child.Nodes[m]);
        Out.RelPos.Add(NodePos);
        Out.Bounds += FBox2D(NodePos, NodePos + FVector2D(Widths[Child.Nodes[m]], Heights[Child.Nodes[m]]));
      }
      NextMinTopY = DesiredRootY + static_cast<float>(Child.Bounds.Max.Y) + InputGap;
    }
  };

  // Track occupied boxes (including any FixedExprs) so deferred nodes and lanes never collide.
  TArray<FBox2D> Occupied;
  for (UMaterialExpression* Fixed : FixedExprs) {
    float FW = 200.0f, FH = 72.0f;
    EstimateMaterialNodeExtent(Fixed, FW, FH);
    const FVector2D FPos(Fixed->MaterialExpressionEditorX, Fixed->MaterialExpressionEditorY);
    Occupied.Emplace(FPos, FPos + FVector2D(FW, FH));
  }

  auto IsBoxClear = [&](const FBox2D& Cand) -> bool {
    const FBox2D Grown(Cand.Min - FVector2D(NodePad), Cand.Max + FVector2D(NodePad));
    for (const FBox2D& Box : Occupied) {
      if (Grown.Min.X < Box.Max.X && Box.Min.X < Grown.Max.X &&
          Grown.Min.Y < Box.Max.Y && Box.Min.Y < Grown.Max.Y) {
        return false;
      }
    }
    return true;
  };

  // 1. Place each Main output swimlane top-to-bottom, aligning the branch root's output pin to Main's actual pin Y
  //    whenever it clears the previous swimlane (keeps BaseColor -> Main.BaseColor dead-straight!).
  float LaneCursorY = -TNumericLimits<float>::Max();
  for (int32 Root : Roots) {
    if (Placed[Root] || bDeferred[Root]) {
      continue;
    }
    TSet<int32> Visited;
    FSubtreeLayout Tree;
    BuildSubtree(Root, FVector2D::ZeroVector, Visited, Tree);

    const float RootX = RightAnchorX - Widths[Root];
    float RootY = 0.0f;
    if (const float* MainPinY = RootMainPinY.Find(Root)) {
      RootY = (*MainPinY) - EstimatePinOffsetY(AutoExprs[Root], 0);
    } else {
      RootY = (LaneCursorY > -1e20f ? LaneCursorY : StartLaneY) - static_cast<float>(Tree.Bounds.Min.Y);
    }
    if (LaneCursorY > -1e20f && RootY + static_cast<float>(Tree.Bounds.Min.Y) < LaneCursorY) {
      RootY = LaneCursorY - static_cast<float>(Tree.Bounds.Min.Y);
    }
    const FVector2D Offset(RootX, RootY);
    for (int32 m = 0; m < Tree.Nodes.Num(); ++m) {
      const int32 Idx = Tree.Nodes[m];
      // Keep exact pixel Y so pin centers stay dead-straight across different title-bar heights; snap X to 16px grid.
      Pos[Idx] = FVector2D(SnapToGrid16(Tree.RelPos[m].X + Offset.X),
                           FMath::RoundToInt(Tree.RelPos[m].Y + Offset.Y));
      Placed[Idx] = true;
      Occupied.Emplace(Pos[Idx], Pos[Idx] + FVector2D(Widths[Idx], Heights[Idx]));
    }
    LaneCursorY = RootY + static_cast<float>(Tree.Bounds.Max.Y) + BranchGap;
  }

  // 2. Place deferred shared nodes (and any upstream trees feeding only them) in reverse topological passes:
  //    each shared node sits 1 column left of its leftmost consumer, centered vertically between its consumers!
  for (int32 Pass = 0; Pass < N; ++Pass) {
    bool bProgress = false;
    for (int32 i = 0; i < N; ++i) {
      if (Placed[i]) {
        continue;
      }
      // Wait until all auto consumers of i are placed (when possible).
      bool bAllConsumersPlaced = true;
      float MinConsumerX = RightAnchorX + HGap;
      float MinConsumerY = TNumericLimits<float>::Max();
      float MaxConsumerY = -TNumericLimits<float>::Max();
      int32 ConsumerCount = 0;
      for (const FOutputEdge& Out : OutAuto[i]) {
        if (!Placed[Out.Consumer]) {
          bAllConsumersPlaced = false;
          break;
        }
        MinConsumerX = FMath::Min(MinConsumerX, static_cast<float>(Pos[Out.Consumer].X));
        const float PinY = static_cast<float>(Pos[Out.Consumer].Y) + Out.ConsumerPin * 28.0f;
        MinConsumerY = FMath::Min(MinConsumerY, PinY);
        MaxConsumerY = FMath::Max(MaxConsumerY, PinY);
        ++ConsumerCount;
      }
      if (!bAllConsumersPlaced && Pass < N - 1) {
        continue;
      }

      TSet<int32> Visited;
      FSubtreeLayout Tree;
      bDeferred[i] = false;
      BuildSubtree(i, FVector2D::ZeroVector, Visited, Tree);

      const float TargetX = (ConsumerCount > 0) ? (MinConsumerX - HGap - Widths[i]) : (RightAnchorX - Widths[i]);
      const float TargetY = (ConsumerCount > 0)
          ? ((MinConsumerY + MaxConsumerY) * 0.5f - Heights[i] * 0.4f)
          : (LaneCursorY - static_cast<float>(Tree.Bounds.Min.Y));

      // Search nearby collision-free slot starting at (TargetX, TargetY): prefer staying near midpoint Y,
      // nudging slightly up/down or stepping left if occupied.
      FVector2D Chosen(TargetX, TargetY);
      bool bFound = false;
      for (int32 ColStep = 0; ColStep <= 4 && !bFound; ++ColStep) {
        const float CandX = TargetX - ColStep * (Widths[i] * 0.6f + HGap);
        for (int32 RowStep = 0; RowStep <= 16 && !bFound; ++RowStep) {
          const int32 Signs[2] = {1, -1};
          const int32 SignCount = (RowStep == 0) ? 1 : 2;
          for (int32 S = 0; S < SignCount; ++S) {
            const float CandY = TargetY + Signs[S] * RowStep * 48.0f;
            const FVector2D CandOffset(CandX, CandY);
            bool bAllClear = true;
            for (int32 m = 0; m < Tree.Nodes.Num(); ++m) {
              const int32 Idx = Tree.Nodes[m];
              const FVector2D NP = Tree.RelPos[m] + CandOffset;
              if (!IsBoxClear(FBox2D(NP, NP + FVector2D(Widths[Idx], Heights[Idx])))) {
                bAllClear = false;
                break;
              }
            }
            if (bAllClear) {
              Chosen = CandOffset;
              bFound = true;
              break;
            }
          }
        }
      }

      for (int32 m = 0; m < Tree.Nodes.Num(); ++m) {
        const int32 Idx = Tree.Nodes[m];
        Pos[Idx] = FVector2D(SnapToGrid16(Tree.RelPos[m].X + Chosen.X),
                             SnapToGrid16(Tree.RelPos[m].Y + Chosen.Y));
        Placed[Idx] = true;
        Occupied.Emplace(Pos[Idx], Pos[Idx] + FVector2D(Widths[Idx], Heights[Idx]));
      }
      LaneCursorY = FMath::Max(LaneCursorY, static_cast<float>(Chosen.Y + Tree.Bounds.Max.Y) + BranchGap);
      bProgress = true;
    }
    if (!bProgress) {
      break;
    }
  }

  // Apply final coordinates to expressions (and sync EdGraphNode if open in editor).
  // Preserve exact Y so pin centers stay dead-straight across nodes with different title bar heights.
  int32 MovedCount = 0;
  for (int32 i = 0; i < N; ++i) {
    UMaterialExpression* Expr = AutoExprs[i];
    const int32 NewX = SnapToGrid16(static_cast<float>(Pos[i].X));
    const int32 NewY = FMath::RoundToInt(static_cast<float>(Pos[i].Y));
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
