#include "Foundation/GraphLayout/McpGraphLayoutDiagnostics.h"
#include "Foundation/GraphLayout/McpWireGeometry.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraph/EdGraphSchema.h"
#include "EdGraphNode_Comment.h"
#include "EdGraphSchema_K2.h"
#include "Foundation/GraphLayout/McpRuled.h"
#include "K2Node_BreakStruct.h"
#include "K2Node_CallFunction.h"
#include "K2Node_Event.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Knot.h"
#include "K2Node_Self.h"
#include "K2Node_VariableGet.h"
#include "Kismet/KismetMathLibrary.h"
#include "UObject/Package.h"

namespace McpGraphLayoutDiag
{
namespace
{
bool IsShownPin(const UEdGraphNode& Node, const UEdGraphPin* Pin)
{
    return Pin && !Pin->bHidden &&
           !(Pin->bAdvancedView && Node.AdvancedPinDisplay == ENodeAdvancedPins::Hidden && Pin->LinkedTo.Num() == 0);
}

bool HasVisibleExecPin(const UEdGraphNode* Node)
{
    if (!Node)
    {
        return false;
    }
    for (const UEdGraphPin* Pin : Node->Pins)
    {
        if (IsShownPin(*Node, Pin) && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
        {
            return true;
        }
    }
    return false;
}

bool IsActiveRootNode(const UEdGraphNode* Node)
{
    if (!Node || Node->IsA<UEdGraphNode_Comment>() || Node->IsA<UK2Node_Knot>())
    {
        return false;
    }
    if (HasVisibleExecPin(Node) || Node->IsA<UK2Node_Event>() || Node->IsA<UK2Node_FunctionEntry>() ||
        Node->IsA<UK2Node_FunctionResult>())
    {
        return true;
    }
    return false;
}

bool IsDelegatePin(const UEdGraphPin* Pin)
{
    return Pin && (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Delegate ||
                   Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_MCDelegate);
}

const UEdGraphPin* FoldUpstreamThroughKnots(const UEdGraphPin* Pin)
{
    TSet<const UEdGraphPin*> Seen;
    const UEdGraphPin* Current = Pin;
    while (Current && !Seen.Contains(Current))
    {
        Seen.Add(Current);
        const UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Current->GetOwningNode());
        if (!Knot)
        {
            return Current;
        }
        const UEdGraphPin* KnotIn = Knot->GetInputPin();
        if (!KnotIn || KnotIn->LinkedTo.Num() != 1 || !KnotIn->LinkedTo[0])
        {
            return Current;
        }
        Current = KnotIn->LinkedTo[0];
    }
    return Current;
}

FString CanonicalSourceId(const UEdGraphNode* Node)
{
    if (!Node)
    {
        return FString();
    }
    if (Node->GetClass() == UK2Node_Self::StaticClass())
    {
        return TEXT("self");
    }
    if (const UK2Node_VariableGet* Getter = Cast<UK2Node_VariableGet>(Node))
    {
        if (Getter->VariableReference.IsSelfContext() && !Getter->VariableReference.IsLocalScope())
        {
            FString Ref;
            FMemberReference::StaticStruct()->ExportText(Ref, &Getter->VariableReference, nullptr, nullptr, PPF_None, nullptr);
            return TEXT("self-get:") + Ref;
        }
        if (Getter->VariableReference.IsLocalScope())
        {
            FString Ref;
            FMemberReference::StaticStruct()->ExportText(Ref, &Getter->VariableReference, nullptr, nullptr, PPF_None, nullptr);
            return TEXT("local-get:") + Ref;
        }
    }
    if (const UK2Node_BreakStruct* BreakStruct = Cast<UK2Node_BreakStruct>(Node))
    {
        if (BreakStruct->GetClass() == UK2Node_BreakStruct::StaticClass() && !HasVisibleExecPin(BreakStruct))
        {
            const UEdGraphPin* SingleInput = nullptr;
            int32 InputCount = 0;
            for (const UEdGraphPin* Pin : BreakStruct->Pins)
            {
                if (Pin && Pin->Direction == EGPD_Input && IsShownPin(*BreakStruct, Pin))
                {
                    SingleInput = Pin;
                    ++InputCount;
                }
            }
            if (InputCount == 1 && SingleInput && SingleInput->LinkedTo.Num() == 1 && SingleInput->LinkedTo[0])
            {
                const UEdGraphPin* Upstream = FoldUpstreamThroughKnots(SingleInput->LinkedTo[0]);
                const FString StructPath = BreakStruct->StructType ? BreakStruct->StructType->GetPathName() : TEXT("struct");
                const FString InputId = CanonicalSourceId(Upstream->GetOwningNode()) + TEXT(".") +
                                        Upstream->PinName.ToString();
                return TEXT("break-struct:") + StructPath + TEXT("(") + InputId + TEXT(")");
            }
        }
    }
    if (const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node))
    {
        const UFunction* Function = Call->GetClass() == UK2Node_CallFunction::StaticClass() && Call->IsNodePure()
            ? Call->GetTargetFunction()
            : nullptr;
        if (Function && !Call->IsLatentFunction() &&
            Function->GetOuter() == UKismetMathLibrary::StaticClass() &&
            Function->HasAllFunctionFlags(FUNC_Native | FUNC_Static | FUNC_BlueprintPure) &&
            !Function->HasAnyFunctionFlags(FUNC_Event | FUNC_BlueprintEvent | FUNC_Net) &&
            !Function->GetName().Contains(TEXT("Random"), ESearchCase::IgnoreCase))
        {
            if (Function->GetName().StartsWith(TEXT("Break")))
            {
                const UEdGraphPin* SingleInput = nullptr;
                int32 InputCount = 0;
                for (const UEdGraphPin* Pin : Call->Pins)
                {
                    if (!Pin || Pin->Direction != EGPD_Input || Pin->PinName == UEdGraphSchema_K2::PN_Self)
                    {
                        continue;
                    }
                    if (IsShownPin(*Call, Pin) || Pin->LinkedTo.Num() > 0)
                    {
                        SingleInput = Pin;
                        ++InputCount;
                    }
                }
                if (InputCount == 1 && SingleInput && SingleInput->LinkedTo.Num() == 1 && SingleInput->LinkedTo[0])
                {
                    const UEdGraphPin* Upstream = FoldUpstreamThroughKnots(SingleInput->LinkedTo[0]);
                    const FString InputId = CanonicalSourceId(Upstream->GetOwningNode()) + TEXT(".") +
                                            Upstream->PinName.ToString();
                    return TEXT("break-call:") + Function->GetPathName() + TEXT("(") + InputId + TEXT(")");
                }
            }
            else
            {
                // Whitelisted deterministic pure math/conversion node: 1 output, exactly 1 linked input (rest literals),
                // no by-ref pins and no RandomStream inputs.
                int32 OutCount = 0;
                int32 LinkedInputs = 0;
                bool bSafeMath = true;
                TArray<FString> ArgTokens;
                for (const UEdGraphPin* Pin : Call->Pins)
                {
                    if (!Pin || Pin->PinName == UEdGraphSchema_K2::PN_Self)
                    {
                        continue;
                    }
                    if (Pin->Direction == EGPD_Output)
                    {
                        if (IsShownPin(*Call, Pin))
                        {
                            ++OutCount;
                            if (Pin->ParentPin || Pin->SubPins.Num() > 0)
                            {
                                bSafeMath = false;
                                break;
                            }
                        }
                        continue;
                    }
                    if (Pin->Direction == EGPD_Input && (IsShownPin(*Call, Pin) || Pin->LinkedTo.Num() > 0))
                    {
                        if (Pin->PinType.bIsReference || Pin->ParentPin || Pin->SubPins.Num() > 0 ||
                            (Pin->PinType.PinSubCategoryObject.IsValid() &&
                             Pin->PinType.PinSubCategoryObject->GetName().Contains(TEXT("RandomStream"), ESearchCase::IgnoreCase)))
                        {
                            bSafeMath = false;
                            break;
                        }
                        if (Pin->LinkedTo.Num() > 1)
                        {
                            bSafeMath = false;
                            break;
                        }
                        if (Pin->LinkedTo.Num() == 1 && Pin->LinkedTo[0])
                        {
                            ++LinkedInputs;
                            const UEdGraphPin* Upstream = FoldUpstreamThroughKnots(Pin->LinkedTo[0]);
                            const FString InputId = CanonicalSourceId(Upstream->GetOwningNode()) + TEXT(".") +
                                                    Upstream->PinName.ToString();
                            ArgTokens.Add(Pin->PinName.ToString() + TEXT("=") + InputId);
                        }
                        else
                        {
                            if (Pin->DefaultObject != nullptr)
                            {
                                bSafeMath = false;
                                break;
                            }
                            ArgTokens.Add(Pin->PinName.ToString() + TEXT("=") + Pin->DefaultValue);
                        }
                    }
                }
                if (bSafeMath && OutCount == 1 && LinkedInputs == 1)
                {
                    return TEXT("pure-math:") + Function->GetPathName() + TEXT("(") + FString::Join(ArgTokens, TEXT(",")) + TEXT(")");
                }
            }
        }
        if (Function && !Call->IsLatentFunction() &&
            Function->HasAllFunctionFlags(FUNC_Native | FUNC_Const) &&
            !Function->HasAnyFunctionFlags(FUNC_Static | FUNC_Event | FUNC_BlueprintEvent | FUNC_Net))
        {
            UEdGraphPin* SelfPin = nullptr;
            bool bExtra = false;
            for (UEdGraphPin* Pin : Call->Pins)
            {
                if (!Pin || Pin->Direction != EGPD_Input)
                {
                    continue;
                }
                if (Pin->PinName == UEdGraphSchema_K2::PN_Self)
                {
                    SelfPin = Pin;
                    continue;
                }
                if (IsShownPin(*Call, Pin) || Pin->LinkedTo.Num() > 0)
                {
                    bExtra = true;
                    break;
                }
            }
            if (!bExtra)
            {
                FString TargetId = TEXT("self");
                if (SelfPin && SelfPin->LinkedTo.Num() == 1 && SelfPin->LinkedTo[0])
                {
                    const UEdGraphPin* Upstream = FoldUpstreamThroughKnots(SelfPin->LinkedTo[0]);
                    TargetId = CanonicalSourceId(Upstream->GetOwningNode()) + TEXT(".") +
                               Upstream->PinName.ToString();
                }
                return TEXT("const-get:") + Function->GetPathName() + TEXT("(") + TargetId + TEXT(")");
            }
        }
    }
    return Node->NodeGuid.ToString();
}

void CollectFoldedTargets(const UEdGraphPin* Pin, TSet<const UEdGraphPin*>& Seen, TArray<FString>& OutTargets)
{
    if (!Pin || Seen.Contains(Pin))
    {
        return;
    }
    Seen.Add(Pin);
    const UEdGraphNode* Owner = Pin->GetOwningNode();
    if (!Owner)
    {
        return;
    }
    if (const UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Owner))
    {
        const UEdGraphPin* OutPin = Knot->GetOutputPin();
        if (OutPin)
        {
            for (const UEdGraphPin* Next : OutPin->LinkedTo)
            {
                CollectFoldedTargets(Next, Seen, OutTargets);
            }
        }
        return;
    }
    OutTargets.Add(CanonicalSourceId(Owner) + TEXT(".") + Pin->PinName.ToString());
}

bool BoxesOverlap(const FBox2D& A, const FBox2D& B)
{
    return A.Min.X < B.Max.X && B.Min.X < A.Max.X && A.Min.Y < B.Max.Y && B.Min.Y < A.Max.Y;
}

FVector2D PinAnchorPoint(const UEdGraphNode& Node, const UEdGraphPin& Pin, const McpRuled::FShape& Shape)
{
    const double X = Pin.Direction == EGPD_Output
        ? static_cast<double>(Node.NodePosX) + static_cast<double>(Shape.Width)
        : static_cast<double>(Node.NodePosX);
    double YOffset = Shape.Height * 0.5;
    if (Pin.PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
    {
        if (Pin.Direction == EGPD_Input && Shape.ExecIn >= 0.0f)
        {
            YOffset = Shape.ExecIn;
        }
        else if (Pin.Direction == EGPD_Output)
        {
            int32 ExecIdx = 0;
            for (const UEdGraphPin* Other : Node.Pins)
            {
                if (IsShownPin(Node, Other) && Other->Direction == EGPD_Output &&
                    Other->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
                {
                    if (Other == &Pin)
                    {
                        if (Shape.ExecOut.IsValidIndex(ExecIdx))
                        {
                            YOffset = Shape.ExecOut[ExecIdx];
                        }
                        break;
                    }
                    ++ExecIdx;
                }
            }
        }
    }
    else if (Pin.Direction == EGPD_Input)
    {
        int32 DataIdx = 0;
        for (const UEdGraphPin* Other : Node.Pins)
        {
            if (IsShownPin(Node, Other) && Other->Direction == EGPD_Input &&
                Other->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec)
            {
                if (Other == &Pin)
                {
                    if (Shape.DataIn.IsValidIndex(DataIdx))
                    {
                        YOffset = Shape.DataIn[DataIdx];
                    }
                    break;
                }
                ++DataIdx;
            }
        }
    }
    else
    {
        int32 DataIdx = 0;
        for (const UEdGraphPin* Other : Node.Pins)
        {
            if (IsShownPin(Node, Other) && Other->Direction == EGPD_Output &&
                Other->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec)
            {
                if (Other == &Pin)
                {
                    if (Shape.DataOut.IsValidIndex(DataIdx))
                    {
                        YOffset = Shape.DataOut[DataIdx];
                    }
                    break;
                }
                ++DataIdx;
            }
        }
    }
    return FVector2D(X, static_cast<double>(Node.NodePosY) + YOffset);
}

TSharedRef<FJsonObject> EdgeIssueToJson(const FEdgeIssue& Issue)
{
    TSharedRef<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("kind"), Issue.Kind);
    Obj->SetStringField(TEXT("edgeType"), Issue.EdgeType);
    Obj->SetStringField(TEXT("fromNodeId"), Issue.FromGuid);
    Obj->SetStringField(TEXT("fromTitle"), Issue.FromTitle);
    Obj->SetStringField(TEXT("fromPin"), Issue.FromPin);
    Obj->SetStringField(TEXT("toNodeId"), Issue.ToGuid);
    Obj->SetStringField(TEXT("toTitle"), Issue.ToTitle);
    Obj->SetStringField(TEXT("toPin"), Issue.ToPin);
    Obj->SetNumberField(TEXT("deltaX"), FMath::RoundToInt(Issue.DeltaX));
    Obj->SetNumberField(TEXT("deltaY"), FMath::RoundToInt(Issue.DeltaY));
    Obj->SetNumberField(TEXT("length"), FMath::RoundToInt(Issue.Length));
    if (Issue.CrossedNodeCount > 0)
    {
        Obj->SetNumberField(TEXT("crossedNodes"), Issue.CrossedNodeCount);
    }
    return Obj;
}

TSharedRef<FJsonObject> LogicalEdgeMetricToJson(const FLogicalEdgeMetric& Metric)
{
    TSharedRef<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("edgeType"), Metric.EdgeType);
    Obj->SetStringField(TEXT("fromNodeId"), Metric.FromGuid);
    Obj->SetStringField(TEXT("fromTitle"), Metric.FromTitle);
    Obj->SetStringField(TEXT("fromPin"), Metric.FromPin);
    Obj->SetStringField(TEXT("toNodeId"), Metric.ToGuid);
    Obj->SetStringField(TEXT("toTitle"), Metric.ToTitle);
    Obj->SetStringField(TEXT("toPin"), Metric.ToPin);
    Obj->SetNumberField(TEXT("directLength"), FMath::RoundToInt(Metric.DirectLength));
    Obj->SetNumberField(TEXT("totalPathLength"), FMath::RoundToInt(Metric.TotalPathLength));
    Obj->SetNumberField(TEXT("detourLength"), FMath::RoundToInt(Metric.DetourLength));
    Obj->SetNumberField(TEXT("knotCount"), Metric.KnotCount);
    Obj->SetNumberField(TEXT("reversalCount"), Metric.ReversalCount);
    return Obj;
}
} // namespace

TSharedRef<FJsonObject> FLayoutQualityReport::ToJson() const
{
    TSharedRef<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetNumberField(TEXT("nodeOverlapCount"), NodeOverlapCount);
    Obj->SetNumberField(TEXT("wireNodeCrossingCount"), WireNodeCrossingCount);
    Obj->SetNumberField(TEXT("dataWireNodeCrossingCount"), DataWireNodeCrossingCount);
    Obj->SetNumberField(TEXT("commentIntrusionCount"), CommentIntrusionCount);
    Obj->SetNumberField(TEXT("backwardExecEdgeCount"), BackwardExecEdgeCount);
    Obj->SetNumberField(TEXT("longCrossRegionExecCount"), LongCrossRegionExecCount);
    Obj->SetNumberField(TEXT("longDelegateEdgeCount"), LongDelegateEdgeCount);
    Obj->SetNumberField(TEXT("longDataEdgeCount"), LongDataEdgeCount);
    Obj->SetNumberField(TEXT("logicalLongDataEdgeCount"), LogicalLongDataEdgeCount);
    Obj->SetNumberField(TEXT("totalDataReversalCount"), TotalDataReversalCount);
    Obj->SetNumberField(TEXT("danglingAutoKnotCount"), DanglingAutoKnotCount);
    Obj->SetNumberField(TEXT("boundaryEdgeCount"), BoundaryEdgeCount);
    Obj->SetNumberField(TEXT("maxDataEdgeLength"), FMath::RoundToInt(MaxDataEdgeLength));
    Obj->SetNumberField(TEXT("maxLogicalDataPathLength"), FMath::RoundToInt(MaxLogicalDataPathLength));
    Obj->SetNumberField(TEXT("maxDisplacement"), FMath::RoundToInt(MaxDisplacement));

    TArray<TSharedPtr<FJsonValue>> IssueArr;
    const int32 MaxIssues = FMath::Min(Issues.Num(), 40);
    for (int32 Index = 0; Index < MaxIssues; ++Index)
    {
        IssueArr.Add(MakeShared<FJsonValueObject>(EdgeIssueToJson(Issues[Index])));
    }
    Obj->SetArrayField(TEXT("issues"), IssueArr);

    if (WorstLogicalEdges.Num() > 0)
    {
        TArray<TSharedPtr<FJsonValue>> LogicalArr;
        const int32 MaxLogical = FMath::Min(WorstLogicalEdges.Num(), 15);
        for (int32 Index = 0; Index < MaxLogical; ++Index)
        {
            LogicalArr.Add(MakeShared<FJsonValueObject>(LogicalEdgeMetricToJson(WorstLogicalEdges[Index])));
        }
        Obj->SetArrayField(TEXT("worstLogicalEdges"), LogicalArr);
    }

    if (BoundaryEdges.Num() > 0)
    {
        TArray<TSharedPtr<FJsonValue>> BoundaryArr;
        const int32 MaxBoundary = FMath::Min(BoundaryEdges.Num(), 40);
        for (int32 Index = 0; Index < MaxBoundary; ++Index)
        {
            BoundaryArr.Add(MakeShared<FJsonValueObject>(EdgeIssueToJson(BoundaryEdges[Index])));
        }
        Obj->SetArrayField(TEXT("boundaryEdges"), BoundaryArr);
    }

    if (UnusedPureGroups.Num() > 0)
    {
        TArray<TSharedPtr<FJsonValue>> GroupsArr;
        for (const TArray<FString>& Group : UnusedPureGroups)
        {
            TArray<TSharedPtr<FJsonValue>> Ids;
            for (const FString& Id : Group)
            {
                Ids.Add(MakeShared<FJsonValueString>(Id));
            }
            GroupsArr.Add(MakeShared<FJsonValueArray>(Ids));
        }
        Obj->SetArrayField(TEXT("unusedPureGroups"), GroupsArr);
    }

    return Obj;
}

bool IsAutoLayoutKnot(const UEdGraphNode* Node)
{
    return Node && Node->IsA<UK2Node_Knot>() && Node->NodeComment.Contains(AutoKnotMarker);
}

void MarkAutoLayoutKnot(UK2Node_Knot* Knot)
{
    if (!Knot)
    {
        return;
    }
    Knot->NodeComment = AutoKnotMarker;
    Knot->bCommentBubbleVisible = false;
    Knot->bCommentBubblePinned = false;
}

namespace
{
int32 CollapseAutoKnotsInternal(UEdGraph* Graph, bool bExecOnly, const TSet<UEdGraphNode*>* ScopeNodes,
                                TArray<FGuid>* OutRemovedGuids,
                                TArray<TPair<UEdGraphPin*, UEdGraphPin*>>* OutAffectedEdges)
{
    if (!Graph)
    {
        return 0;
    }
    TSet<UK2Node_Knot*> MatchingAutoKnots;
    TArray<UK2Node_Knot*> OrderedAutoKnots;
    for (UEdGraphNode* Node : Graph->Nodes)
    {
        UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Node);
        if (!Knot || !IsAutoLayoutKnot(Knot))
        {
            continue;
        }
        UEdGraphPin* InPin = Knot->GetInputPin();
        UEdGraphPin* OutPin = Knot->GetOutputPin();
        if (!InPin || !OutPin)
        {
            continue;
        }
        const bool bIsExec = InPin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec &&
                             OutPin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
        if (bExecOnly != bIsExec)
        {
            continue;
        }
        MatchingAutoKnots.Add(Knot);
        OrderedAutoKnots.Add(Knot);
    }
    if (OrderedAutoKnots.Num() == 0)
    {
        return 0;
    }

    TArray<UK2Node_Knot*> Candidates;
    if (!ScopeNodes)
    {
        Candidates = MoveTemp(OrderedAutoKnots);
    }
    else
    {
        // Whole-chain invalidation: if any endpoint or auto-knot in a connected auto-knot chain
        // (including multi-hop pairs and shared trunks) touches ScopeNodes, collapse the entire
        // auto-knot chain together. Manual knots are not in MatchingAutoKnots and act as hard boundaries.
        TSet<UK2Node_Knot*> Affected;
        TArray<UK2Node_Knot*> Open;
        for (UK2Node_Knot* Knot : OrderedAutoKnots)
        {
            bool bTouchesScope = ScopeNodes->Contains(Knot);
            if (!bTouchesScope)
            {
                for (const UEdGraphPin* Linked : Knot->GetInputPin()->LinkedTo)
                {
                    if (Linked && ScopeNodes->Contains(Linked->GetOwningNode()))
                    {
                        bTouchesScope = true;
                        break;
                    }
                }
            }
            if (!bTouchesScope)
            {
                for (const UEdGraphPin* Linked : Knot->GetOutputPin()->LinkedTo)
                {
                    if (Linked && ScopeNodes->Contains(Linked->GetOwningNode()))
                    {
                        bTouchesScope = true;
                        break;
                    }
                }
            }
            if (bTouchesScope && !Affected.Contains(Knot))
            {
                Affected.Add(Knot);
                Open.Add(Knot);
            }
        }
        while (Open.Num() > 0)
        {
            UK2Node_Knot* Current = Open.Pop(EAllowShrinking::No);
            const auto VisitPin = [&](const UEdGraphPin* Pin)
            {
                if (!Pin)
                {
                    return;
                }
                for (const UEdGraphPin* Linked : Pin->LinkedTo)
                {
                    UK2Node_Knot* Neighbor = Linked ? Cast<UK2Node_Knot>(Linked->GetOwningNode()) : nullptr;
                    if (Neighbor && MatchingAutoKnots.Contains(Neighbor) && !Affected.Contains(Neighbor))
                    {
                        Affected.Add(Neighbor);
                        Open.Add(Neighbor);
                    }
                }
            };
            VisitPin(Current->GetInputPin());
            VisitPin(Current->GetOutputPin());
        }
        for (UK2Node_Knot* Knot : OrderedAutoKnots)
        {
            if (Affected.Contains(Knot))
            {
                Candidates.Add(Knot);
            }
        }
    }
    if (Candidates.Num() == 0)
    {
        return 0;
    }

    TSet<UEdGraphNode*> CandidateNodes;
    CandidateNodes.Reserve(Candidates.Num());
    for (UK2Node_Knot* Knot : Candidates)
    {
        CandidateNodes.Add(Knot);
    }

    Graph->Modify();
    const UEdGraphSchema* Schema = Graph->GetSchema();
    int32 Removed = 0;
    for (UK2Node_Knot* Knot : Candidates)
    {
        UEdGraphPin* InPin = Knot->GetInputPin();
        UEdGraphPin* OutPin = Knot->GetOutputPin();
        const TArray<UEdGraphPin*> Sources = InPin->LinkedTo;
        const TArray<UEdGraphPin*> Targets = OutPin->LinkedTo;
        Knot->Modify();
        InPin->BreakAllPinLinks(true);
        OutPin->BreakAllPinLinks(true);
        for (UEdGraphPin* Source : Sources)
        {
            if (!Source || !Source->GetOwningNode())
            {
                continue;
            }
            for (UEdGraphPin* Target : Targets)
            {
                if (!Target || !Target->GetOwningNode() || Source->GetOwningNode() == Target->GetOwningNode())
                {
                    continue;
                }
                Source->GetOwningNode()->Modify();
                Target->GetOwningNode()->Modify();
                bool bConnected = Source->LinkedTo.Contains(Target);
                if (!bConnected && Schema)
                {
                    bConnected = Schema->TryCreateConnection(Source, Target) || Source->LinkedTo.Contains(Target);
                }
                if (!bConnected)
                {
                    // Never silently drop a previously valid wire when collapsing an auto-knot.
                    Source->MakeLinkTo(Target);
                }
                if (OutAffectedEdges &&
                    !CandidateNodes.Contains(Source->GetOwningNode()) &&
                    !CandidateNodes.Contains(Target->GetOwningNode()))
                {
                    OutAffectedEdges->AddUnique(TPair<UEdGraphPin*, UEdGraphPin*>(Source, Target));
                }
            }
        }
        if (OutRemovedGuids)
        {
            OutRemovedGuids->Add(Knot->NodeGuid);
        }
        Graph->RemoveNode(Knot);
        ++Removed;
    }
    return Removed;
}
} // namespace

int32 CollapseAutoExecKnots(UEdGraph* Graph, const TSet<UEdGraphNode*>* ScopeNodes, TArray<FGuid>* OutRemovedGuids)
{
    return CollapseAutoKnotsInternal(Graph, /*bExecOnly=*/true, ScopeNodes, OutRemovedGuids, nullptr);
}

int32 CollapseAutoDataKnots(UEdGraph* Graph, const TSet<UEdGraphNode*>* ScopeNodes, TArray<FGuid>* OutRemovedGuids,
                            TArray<TPair<UEdGraphPin*, UEdGraphPin*>>* OutAffectedEdges)
{
    return CollapseAutoKnotsInternal(Graph, /*bExecOnly=*/false, ScopeNodes, OutRemovedGuids, OutAffectedEdges);
}

TArray<FString> BuildSemanticTopologyFingerprint(const UEdGraph* Graph)
{
    TArray<FString> Rows;
    if (!Graph)
    {
        return Rows;
    }
    const UK2Node_FunctionEntry* Entry = nullptr;
    for (const UEdGraphNode* Node : Graph->Nodes)
    {
        if (const UK2Node_FunctionEntry* Candidate = Cast<UK2Node_FunctionEntry>(Node))
        {
            Entry = Candidate;
            break;
        }
    }
    for (const UEdGraphNode* Node : Graph->Nodes)
    {
        if (!Node || Node->IsA<UEdGraphNode_Comment>() || Node->IsA<UK2Node_Knot>())
        {
            continue;
        }
        const auto AddFingerprintRow = [&Rows](const FString& Row, const FString& Target)
        {
            // Canonicalized pure helper nodes (const-get, break-struct, break-call, pure-math) already encode their
            // exact input inside their canonical ID; deduplicating their incoming helper wires keeps the
            // fingerprint invariant when localized copies are materialized.
            const bool bCanonicalHelperTarget = Target.StartsWith(TEXT("const-get:")) ||
                                                Target.StartsWith(TEXT("break-struct:")) ||
                                                Target.StartsWith(TEXT("break-call:")) ||
                                                Target.StartsWith(TEXT("pure-math:"));
            if (bCanonicalHelperTarget)
            {
                Rows.AddUnique(Row);
            }
            else
            {
                Rows.Add(Row);
            }
        };
        if (Entry)
        {
            if (const UK2Node_VariableGet* Getter = Cast<UK2Node_VariableGet>(Node))
            {
                if (Getter->VariableReference.IsLocalScope() && Entry->FindPin(Getter->GetVarName(), EGPD_Output))
                {
                    if (const UEdGraphPin* OutPin = Getter->FindPin(Getter->GetVarName(), EGPD_Output))
                    {
                        TSet<const UEdGraphPin*> Seen;
                        TArray<FString> Targets;
                        for (const UEdGraphPin* Linked : OutPin->LinkedTo)
                        {
                            CollectFoldedTargets(Linked, Seen, Targets);
                        }
                        const FString EntryId = CanonicalSourceId(Entry);
                        for (const FString& Target : Targets)
                        {
                            AddFingerprintRow(EntryId + TEXT(".") + OutPin->PinName.ToString() + TEXT("->") + Target, Target);
                        }
                    }
                    continue;
                }
            }
        }
        const FString FromId = CanonicalSourceId(Node);
        for (const UEdGraphPin* Pin : Node->Pins)
        {
            if (!Pin || Pin->Direction != EGPD_Output)
            {
                continue;
            }
            TSet<const UEdGraphPin*> Seen;
            TArray<FString> Targets;
            for (const UEdGraphPin* Linked : Pin->LinkedTo)
            {
                CollectFoldedTargets(Linked, Seen, Targets);
            }
            for (const FString& Target : Targets)
            {
                AddFingerprintRow(FromId + TEXT(".") + Pin->PinName.ToString() + TEXT("->") + Target, Target);
            }
        }
    }
    Rows.Sort();
    return Rows;
}

FTopologyDiff DiffTopologyFingerprints(const TArray<FString>& Before, const TArray<FString>& After)
{
    FTopologyDiff Diff;
    int32 I = 0;
    int32 J = 0;
    while (I < Before.Num() && J < After.Num())
    {
        if (Before[I] == After[J])
        {
            ++I;
            ++J;
        }
        else if (Before[I] < After[J])
        {
            if (Diff.FirstMissing.IsEmpty())
            {
                Diff.FirstMissing = Before[I];
            }
            ++Diff.MissingCount;
            ++I;
        }
        else
        {
            if (Diff.FirstUnexpected.IsEmpty())
            {
                Diff.FirstUnexpected = After[J];
            }
            ++Diff.UnexpectedCount;
            ++J;
        }
    }
    while (I < Before.Num())
    {
        if (Diff.FirstMissing.IsEmpty())
        {
            Diff.FirstMissing = Before[I];
        }
        ++Diff.MissingCount;
        ++I;
    }
    while (J < After.Num())
    {
        if (Diff.FirstUnexpected.IsEmpty())
        {
            Diff.FirstUnexpected = After[J];
        }
        ++Diff.UnexpectedCount;
        ++J;
    }
    return Diff;
}

FGraphLayoutSnapshot FGraphLayoutSnapshot::Capture(UEdGraph* Graph)
{
    FGraphLayoutSnapshot Snapshot;
    if (!Graph)
    {
        return Snapshot;
    }
    if (const UPackage* Package = Graph->GetOutermost())
    {
        Snapshot.bPackageWasDirty = Package->IsDirty();
    }
    Snapshot.Nodes.Reserve(Graph->Nodes.Num());
    for (UEdGraphNode* Node : Graph->Nodes)
    {
        if (!Node)
        {
            continue;
        }
        FNodeState State;
        State.Node = Node;
        State.PosX = Node->NodePosX;
        State.PosY = Node->NodePosY;
        if (const UEdGraphNode_Comment* Comment = Cast<UEdGraphNode_Comment>(Node))
        {
            State.bIsComment = true;
            State.CommentWidth = Comment->NodeWidth;
            State.CommentHeight = Comment->NodeHeight;
        }
        Snapshot.Nodes.Add(State);
        for (UEdGraphPin* Pin : Node->Pins)
        {
            if (!Pin)
            {
                continue;
            }
            Snapshot.Pins.Add({Pin, Pin->PinType});
            if (Pin->Direction == EGPD_Output)
            {
                for (UEdGraphPin* Target : Pin->LinkedTo)
                {
                    if (Target && Target->GetOwningNode())
                    {
                        Snapshot.Links.Emplace(Pin, Target);
                    }
                }
            }
        }
    }
    Snapshot.bCaptured = true;
    return Snapshot;
}

bool FGraphLayoutSnapshot::Restore(UEdGraph* Graph) const
{
    if (!Graph || !bCaptured)
    {
        return false;
    }
    TSet<UEdGraphNode*> OriginalSet;
    OriginalSet.Reserve(Nodes.Num());
    for (const FNodeState& State : Nodes)
    {
        if (State.Node)
        {
            OriginalSet.Add(State.Node);
        }
    }

    // 1. Remove any nodes added during the aborted layout (auto-knots, localized getters, etc.).
    TArray<UEdGraphNode*> AddedNodes;
    for (UEdGraphNode* LiveNode : Graph->Nodes)
    {
        if (LiveNode && !OriginalSet.Contains(LiveNode))
        {
            AddedNodes.Add(LiveNode);
        }
    }
    for (UEdGraphNode* Added : AddedNodes)
    {
        for (UEdGraphPin* Pin : Added->Pins)
        {
            if (Pin)
            {
                Pin->BreakAllPinLinks(true);
            }
        }
        Graph->RemoveNode(Added);
    }

    // 2. Re-attach any original nodes that were removed (e.g. collapsed auto-knots).
    TSet<UEdGraphNode*> LiveSet(Graph->Nodes);
    for (const FNodeState& State : Nodes)
    {
        if (State.Node && !LiveSet.Contains(State.Node))
        {
            Graph->AddNode(State.Node, /*bUserAction=*/false, /*bSelectNewNode=*/false);
            LiveSet.Add(State.Node);
        }
    }

    // 3. Reset all pin link arrays and restore exact pin types before re-linking.
    for (const FPinState& PinState : Pins)
    {
        if (PinState.Pin)
        {
            PinState.Pin->LinkedTo.Reset();
            PinState.Pin->PinType = PinState.PinType;
        }
    }

    // 4. Restore exact original pin links without triggering schema conversion side-effects.
    for (const TPair<UEdGraphPin*, UEdGraphPin*>& Link : Links)
    {
        if (Link.Key && Link.Value)
        {
            Link.Key->MakeLinkTo(Link.Value);
        }
    }

    // 5. Restore exact node coordinates and comment box dimensions.
    for (const FNodeState& State : Nodes)
    {
        if (!State.Node)
        {
            continue;
        }
        State.Node->NodePosX = State.PosX;
        State.Node->NodePosY = State.PosY;
        if (State.bIsComment)
        {
            if (UEdGraphNode_Comment* Comment = Cast<UEdGraphNode_Comment>(State.Node))
            {
                Comment->NodeWidth = State.CommentWidth;
                Comment->NodeHeight = State.CommentHeight;
            }
        }
    }

    Graph->NotifyGraphChanged();
    if (UPackage* Package = Graph->GetOutermost())
    {
        Package->SetDirtyFlag(bPackageWasDirty);
    }
    return true;
}

TArray<TArray<UEdGraphNode*>> FindUnusedPureGroups(const UEdGraph* Graph, const TSet<UEdGraphNode*>* Ignore)
{
    TArray<TArray<UEdGraphNode*>> Groups;
    if (!Graph)
    {
        return Groups;
    }

    TSet<UEdGraphNode*> Active;
    TArray<UEdGraphNode*> Open;
    for (UEdGraphNode* Node : Graph->Nodes)
    {
        if (!Node || (Ignore && Ignore->Contains(Node)))
        {
            continue;
        }
        if (IsActiveRootNode(Node))
        {
            Active.Add(Node);
            Open.Add(Node);
        }
    }

    // Reverse BFS along data/delegate inputs (passing through knots) to find all consumed pure nodes.
    while (Open.Num() > 0)
    {
        UEdGraphNode* Current = Open.Pop(EAllowShrinking::No);
        for (const UEdGraphPin* Pin : Current->Pins)
        {
            if (!Pin || Pin->Direction != EGPD_Input || Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
            {
                continue;
            }
            for (const UEdGraphPin* Linked : Pin->LinkedTo)
            {
                UEdGraphNode* Producer = Linked ? Linked->GetOwningNode() : nullptr;
                if (!Producer || Producer->GetGraph() != Graph || (Ignore && Ignore->Contains(Producer)) ||
                    Active.Contains(Producer))
                {
                    continue;
                }
                Active.Add(Producer);
                Open.Add(Producer);
            }
        }
    }

    TSet<UEdGraphNode*> UnusedPure;
    for (UEdGraphNode* Node : Graph->Nodes)
    {
        if (!Node || Node->IsA<UEdGraphNode_Comment>() || Node->IsA<UK2Node_Knot>() ||
            (Ignore && Ignore->Contains(Node)) || Active.Contains(Node))
        {
            continue;
        }
        UnusedPure.Add(Node);
    }

    TSet<UEdGraphNode*> Visited;
    for (UEdGraphNode* Seed : UnusedPure)
    {
        if (Visited.Contains(Seed))
        {
            continue;
        }
        TArray<UEdGraphNode*> Component;
        TArray<UEdGraphNode*> Queue = {Seed};
        Visited.Add(Seed);
        while (Queue.Num() > 0)
        {
            UEdGraphNode* Cur = Queue.Pop(EAllowShrinking::No);
            if (UnusedPure.Contains(Cur))
            {
                Component.Add(Cur);
            }
            for (const UEdGraphPin* Pin : Cur->Pins)
            {
                if (!Pin)
                {
                    continue;
                }
                for (const UEdGraphPin* Linked : Pin->LinkedTo)
                {
                    UEdGraphNode* Neigh = Linked ? Linked->GetOwningNode() : nullptr;
                    if (!Neigh || Neigh->GetGraph() != Graph || Visited.Contains(Neigh))
                    {
                        continue;
                    }
                    if (UnusedPure.Contains(Neigh) || (Neigh->IsA<UK2Node_Knot>() && !Active.Contains(Neigh)))
                    {
                        Visited.Add(Neigh);
                        Queue.Add(Neigh);
                    }
                }
            }
        }
        Component.Sort([](const UEdGraphNode& A, const UEdGraphNode& B)
        {
            return A.NodeGuid.ToString() < B.NodeGuid.ToString();
        });
        if (Component.Num() > 0)
        {
            Groups.Add(MoveTemp(Component));
        }
    }
    Groups.Sort([](const TArray<UEdGraphNode*>& A, const TArray<UEdGraphNode*>& B)
    {
        return A[0]->NodeGuid.ToString() < B[0]->NodeGuid.ToString();
    });
    return Groups;
}

TMap<const UEdGraphNode*, FBox2D> MeasureNodeBoxes(const UEdGraph* Graph, const TSet<UEdGraphNode*>* Ignore)
{
    TMap<const UEdGraphNode*, FBox2D> Boxes;
    if (!Graph)
    {
        return Boxes;
    }
    TMap<const UEdGraphNode*, McpRuled::FShape> Shapes;
    McpRuled::MeasureGraphShapes(Graph, Shapes);
    for (const UEdGraphNode* Node : Graph->Nodes)
    {
        if (!Node || Node->IsA<UEdGraphNode_Comment>() || (Ignore && Ignore->Contains(const_cast<UEdGraphNode*>(Node))))
        {
            continue;
        }
        const McpRuled::FShape* ShapePtr = Shapes.Find(Node);
        const McpRuled::FShape Shape = ShapePtr ? *ShapePtr : McpRuled::EstimateShape(*Node);
        const FVector2D TopLeft(Node->NodePosX, Node->NodePosY);
        Boxes.Add(Node, FBox2D(TopLeft, TopLeft + FVector2D(Shape.Width, Shape.Height)));
    }
    return Boxes;
}

TArray<FCommentGroup> CollectCommentGroups(const UEdGraph* Graph, const TMap<const UEdGraphNode*, FBox2D>& NodeBoxes)
{
    TArray<FCommentGroup> Groups;
    if (!Graph)
    {
        return Groups;
    }
    for (UEdGraphNode* Node : Graph->Nodes)
    {
        UEdGraphNode_Comment* Comment = Cast<UEdGraphNode_Comment>(Node);
        if (!Comment)
        {
            continue;
        }
        FCommentGroup Group;
        Group.Comment = Comment;
        Group.Depth = Comment->CommentDepth;
        const FVector2D TopLeft(Comment->NodePosX, Comment->NodePosY);
        const FVector2D Size(FMath::Max(64, Comment->NodeWidth), FMath::Max(48, Comment->NodeHeight));
        Group.OriginalBounds = FBox2D(TopLeft, TopLeft + Size);
        for (const TPair<const UEdGraphNode*, FBox2D>& Entry : NodeBoxes)
        {
            const FBox2D& Box = Entry.Value;
            const FVector2D Center = Box.GetCenter();
            bool bInside = Group.OriginalBounds.IsInsideOrOn(Center);
            if (!bInside && BoxesOverlap(Group.OriginalBounds, Box))
            {
                const double InterW = FMath::Max(0.0, FMath::Min(Group.OriginalBounds.Max.X, Box.Max.X) -
                                                      FMath::Max(Group.OriginalBounds.Min.X, Box.Min.X));
                const double InterH = FMath::Max(0.0, FMath::Min(Group.OriginalBounds.Max.Y, Box.Max.Y) -
                                                      FMath::Max(Group.OriginalBounds.Min.Y, Box.Min.Y));
                const double BoxArea = FMath::Max(1.0, Box.GetArea());
                bInside = (InterW * InterH) / BoxArea >= 0.5;
            }
            if (bInside)
            {
                Group.Members.Add(const_cast<UEdGraphNode*>(Entry.Key));
            }
        }
        Group.bWasEmpty = Group.Members.Num() == 0;
        Groups.Add(MoveTemp(Group));
    }

    // Innermost (highest CommentDepth) first, then smallest area first so nested/overlapping comments resolve consistently.
    Groups.Sort([](const FCommentGroup& A, const FCommentGroup& B)
    {
        if (A.Depth != B.Depth)
        {
            return A.Depth > B.Depth;
        }
        const double AreaA = A.OriginalBounds.GetArea();
        const double AreaB = B.OriginalBounds.GetArea();
        if (!FMath::IsNearlyEqual(AreaA, AreaB, 1.0))
        {
            return AreaA < AreaB;
        }
        return A.Comment->NodeGuid.ToString() < B.Comment->NodeGuid.ToString();
    });
    return Groups;
}

UEdGraphNode_Comment* FindPrimaryOwnerComment(const UEdGraphNode* Node, const TArray<FCommentGroup>& Groups)
{
    if (!Node)
    {
        return nullptr;
    }
    for (const FCommentGroup& Group : Groups)
    {
        if (Group.Members.Contains(const_cast<UEdGraphNode*>(Node)))
        {
            return Group.Comment;
        }
    }
    return nullptr;
}

int32 SyncAndRefitComments(const TArray<FCommentGroup>& Groups,
                           const TMap<const UEdGraphNode*, FVector2D>& OldPositions,
                           const TMap<const UEdGraphNode*, FBox2D>& NewBoxes,
                           bool bAllowShrinkOnFullReflow,
                           TArray<UEdGraphNode_Comment*>* OutUpdated)
{
    constexpr double PadX = 32.0;
    constexpr double PadTop = 56.0;
    constexpr double PadBottom = 32.0;
    int32 UpdatedCount = 0;

    // Groups are ordered innermost first so outer comments can encompass updated nested comments.
    TMap<const UEdGraphNode_Comment*, FBox2D> FinalCommentBoxes;
    for (const FCommentGroup& Group : Groups)
    {
        if (!Group.Comment)
        {
            continue;
        }
        FinalCommentBoxes.Add(Group.Comment, Group.OriginalBounds);
    }

    for (const FCommentGroup& Group : Groups)
    {
        if (!Group.Comment || Group.Members.Num() == 0)
        {
            continue;
        }
        int32 MovedMembers = 0;
        bool bUniformDelta = true;
        FVector2D SharedDelta = FVector2D::ZeroVector;
        FBox2D MemberBounds(ForceInit);
        for (UEdGraphNode* Member : Group.Members)
        {
            if (!Member)
            {
                continue;
            }
            const FBox2D* NewBox = NewBoxes.Find(Member);
            if (!NewBox)
            {
                continue;
            }
            MemberBounds += *NewBox;
            if (const FVector2D* OldPos = OldPositions.Find(Member))
            {
                const FVector2D Delta = FVector2D(Member->NodePosX, Member->NodePosY) - *OldPos;
                if (FMath::Abs(Delta.X) > 0.5 || FMath::Abs(Delta.Y) > 0.5)
                {
                    if (MovedMembers == 0)
                    {
                        SharedDelta = Delta;
                    }
                    else if (!Delta.Equals(SharedDelta, 1.5))
                    {
                        bUniformDelta = false;
                    }
                    ++MovedMembers;
                }
                else if (MovedMembers > 0)
                {
                    bUniformDelta = false;
                }
            }
        }
        if (MovedMembers == 0 || !MemberBounds.bIsValid)
        {
            continue;
        }

        // Also wrap nested child comments that originally sat inside this comment.
        for (const FCommentGroup& Other : Groups)
        {
            if (Other.Comment == Group.Comment || !Other.Comment)
            {
                continue;
            }
            if (Group.OriginalBounds.IsInsideOrOn(Other.OriginalBounds.Min) &&
                Group.OriginalBounds.IsInsideOrOn(Other.OriginalBounds.Max))
            {
                if (const FBox2D* ChildFinal = FinalCommentBoxes.Find(Other.Comment))
                {
                    MemberBounds += *ChildFinal;
                }
            }
        }

        FBox2D TargetBounds(ForceInit);
        if (bUniformDelta && MovedMembers == Group.Members.Num())
        {
            TargetBounds = Group.OriginalBounds.ShiftBy(SharedDelta);
        }
        else
        {
            const FBox2D Tight(MemberBounds.Min - FVector2D(PadX, PadTop),
                               MemberBounds.Max + FVector2D(PadX, PadBottom));
            if (bAllowShrinkOnFullReflow && MovedMembers == Group.Members.Num())
            {
                TargetBounds = Tight;
            }
            else
            {
                TargetBounds = Group.OriginalBounds;
                TargetBounds += Tight;
            }
        }

        // A union with a displaced input must never adopt unrelated logic. Check
        // membership against the pre-edit snapshot, before the expanded box can
        // become the next edit's source of truth. Allow nested members to grow.
        if (!bAllowShrinkOnFullReflow && MovedMembers < Group.Members.Num())
        {
            TSet<const UEdGraphNode*> Allowed;
            for (const UEdGraphNode* Member : Group.Members) { Allowed.Add(Member); }
            for (const FCommentGroup& Child : Groups)
            {
                if (Child.Comment != Group.Comment &&
                    Group.OriginalBounds.IsInsideOrOn(Child.OriginalBounds.Min) &&
                    Group.OriginalBounds.IsInsideOrOn(Child.OriginalBounds.Max))
                {
                    for (const UEdGraphNode* Member : Child.Members) { Allowed.Add(Member); }
                }
            }
            bool bCapturesForeignNode = false;
            for (const auto& Entry : NewBoxes)
            {
                if (Allowed.Contains(Entry.Key) || IsAutoLayoutKnot(Entry.Key)) { continue; }
                const FVector2D Center = Entry.Value.GetCenter();
                if (TargetBounds.IsInsideOrOn(Center) && !Group.OriginalBounds.IsInsideOrOn(Center))
                {
                    bCapturesForeignNode = true;
                    break;
                }
            }
            if (bCapturesForeignNode) { continue; }
        }

        const int32 NewX = FMath::RoundToInt(TargetBounds.Min.X);
        const int32 NewY = FMath::RoundToInt(TargetBounds.Min.Y);
        const int32 NewW = FMath::Max(64, FMath::RoundToInt(TargetBounds.Max.X - TargetBounds.Min.X));
        const int32 NewH = FMath::Max(48, FMath::RoundToInt(TargetBounds.Max.Y - TargetBounds.Min.Y));
        if (Group.Comment->NodePosX != NewX || Group.Comment->NodePosY != NewY ||
            Group.Comment->NodeWidth != NewW || Group.Comment->NodeHeight != NewH)
        {
            Group.Comment->Modify();
            Group.Comment->NodePosX = NewX;
            Group.Comment->NodePosY = NewY;
            Group.Comment->NodeWidth = NewW;
            Group.Comment->NodeHeight = NewH;
            ++UpdatedCount;
            if (OutUpdated)
            {
                OutUpdated->Add(Group.Comment);
            }
        }
        FinalCommentBoxes.Add(Group.Comment,
                              FBox2D(FVector2D(NewX, NewY), FVector2D(NewX + NewW, NewY + NewH)));
    }
    return UpdatedCount;
}

FLayoutQualityReport AnalyzeGraphQuality(const UEdGraph* Graph,
                                         const TSet<UEdGraphNode*>* ScopeNodes,
                                         const TMap<const UEdGraphNode*, FBox2D>* CachedBoxes,
                                         const TArray<FCommentGroup>* OriginalComments,
                                         const TMap<const UEdGraphNode*, FVector2D>* OldPositions)
{
    FLayoutQualityReport Report;
    if (!Graph)
    {
        return Report;
    }

    TMap<const UEdGraphNode*, McpRuled::FShape> Shapes;
    McpRuled::MeasureGraphShapes(Graph, Shapes);
    TMap<const UEdGraphNode*, FBox2D> LocalBoxes;
    TArray<const UEdGraphNode*> AllNodes;
    for (const UEdGraphNode* Node : Graph->Nodes)
    {
        if (!Node || Node->IsA<UEdGraphNode_Comment>())
        {
            continue;
        }
        AllNodes.Add(Node);
        const McpRuled::FShape* ShapePtr = Shapes.Find(Node);
        const McpRuled::FShape Shape = ShapePtr ? *ShapePtr : McpRuled::EstimateShape(*Node);
        if (!ShapePtr)
        {
            Shapes.Add(Node, Shape);
        }
        if (CachedBoxes && CachedBoxes->Contains(Node))
        {
            LocalBoxes.Add(Node, (*CachedBoxes)[Node]);
        }
        else
        {
            const FVector2D At(Node->NodePosX, Node->NodePosY);
            LocalBoxes.Add(Node, FBox2D(At, At + FVector2D(Shape.Width, Shape.Height)));
        }
    }

    const auto InScope = [ScopeNodes](const UEdGraphNode* Node) -> bool
    {
        return !ScopeNodes || ScopeNodes->Contains(const_cast<UEdGraphNode*>(Node));
    };

    // 1. Node overlaps & max displacement & dangling auto-knots.
    for (int32 I = 0; I < AllNodes.Num(); ++I)
    {
        const UEdGraphNode* A = AllNodes[I];
        const FBox2D& BoxA = LocalBoxes[A];
        if (OldPositions)
        {
            if (const FVector2D* OldPos = OldPositions->Find(A))
            {
                const double Dist = (FVector2D(A->NodePosX, A->NodePosY) - *OldPos).Size();
                Report.MaxDisplacement = FMath::Max(Report.MaxDisplacement, Dist);
            }
        }
        if (IsAutoLayoutKnot(A))
        {
            const UK2Node_Knot* Knot = CastChecked<UK2Node_Knot>(A);
            const UEdGraphPin* InPin = Knot->GetInputPin();
            const UEdGraphPin* OutPin = Knot->GetOutputPin();
            if (!InPin || !OutPin || InPin->LinkedTo.Num() == 0 || OutPin->LinkedTo.Num() == 0)
            {
                ++Report.DanglingAutoKnotCount;
            }
        }
        for (int32 J = 0; J < I; ++J)
        {
            const UEdGraphNode* B = AllNodes[J];
            if ((InScope(A) || InScope(B)) && BoxesOverlap(BoxA, LocalBoxes[B]))
            {
                ++Report.NodeOverlapCount;
            }
        }
    }

    // 2. Comment intrusions (moved nodes landing inside an untouched comment they did not originally belong to).
    if (OriginalComments && OldPositions)
    {
        for (const UEdGraphNode* Node : AllNodes)
        {
            const FVector2D* OldPos = OldPositions->Find(Node);
            if (!OldPos)
            {
                continue;
            }
            if (FVector2D(Node->NodePosX, Node->NodePosY).Equals(*OldPos, 0.5))
            {
                continue;
            }
            const FVector2D Center = LocalBoxes[Node].GetCenter();
            for (const FCommentGroup& Group : *OriginalComments)
            {
                if (!Group.Comment || Group.Members.Contains(const_cast<UEdGraphNode*>(Node)))
                {
                    continue;
                }
                const FBox2D CurrentCommentBox(
                    FVector2D(Group.Comment->NodePosX, Group.Comment->NodePosY),
                    FVector2D(Group.Comment->NodePosX + Group.Comment->NodeWidth,
                              Group.Comment->NodePosY + Group.Comment->NodeHeight));
                if (CurrentCommentBox.IsInsideOrOn(Center))
                {
                    ++Report.CommentIntrusionCount;
                    break;
                }
            }
        }
    }

    // 3. Edge quality: backward execs, long cross-region execs, long delegates, wire-node crossings, boundary edges.
    for (const UEdGraphNode* From : AllNodes)
    {
        const McpRuled::FShape& FromShape = Shapes[From];
        for (const UEdGraphPin* OutPin : From->Pins)
        {
            if (!IsShownPin(*From, OutPin) || OutPin->Direction != EGPD_Output)
            {
                continue;
            }
            const bool bExec = OutPin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
            const bool bDelegate = IsDelegatePin(OutPin);
            const FVector2D FromPt = PinAnchorPoint(*From, *OutPin, FromShape);
            for (const UEdGraphPin* InPin : OutPin->LinkedTo)
            {
                const UEdGraphNode* To = InPin ? InPin->GetOwningNode() : nullptr;
                if (!To || To == From || !LocalBoxes.Contains(To))
                {
                    continue;
                }
                const bool bFromIn = InScope(From);
                const bool bToIn = InScope(To);
                if (!bFromIn && !bToIn)
                {
                    continue;
                }

                const FVector2D ToPt = PinAnchorPoint(*To, *InPin, Shapes[To]);
                const FVector2D Delta = ToPt - FromPt;
                const double Length = Delta.Size();
                const FString EdgeType = bExec ? TEXT("exec") : (bDelegate ? TEXT("delegate") : TEXT("data"));

                auto MakeIssue = [&](const TCHAR* Kind, int32 Crossed) -> FEdgeIssue
                {
                    FEdgeIssue Issue;
                    Issue.Kind = Kind;
                    Issue.EdgeType = EdgeType;
                    Issue.FromGuid = From->NodeGuid.ToString();
                    Issue.FromTitle = From->GetNodeTitle(ENodeTitleType::ListView).ToString();
                    Issue.FromPin = OutPin->PinName.ToString();
                    Issue.ToGuid = To->NodeGuid.ToString();
                    Issue.ToTitle = To->GetNodeTitle(ENodeTitleType::ListView).ToString();
                    Issue.ToPin = InPin->PinName.ToString();
                    Issue.DeltaX = Delta.X;
                    Issue.DeltaY = Delta.Y;
                    Issue.Length = Length;
                    Issue.CrossedNodeCount = Crossed;
                    return Issue;
                };

                if (ScopeNodes && (bFromIn != bToIn))
                {
                    ++Report.BoundaryEdgeCount;
                    Report.BoundaryEdges.Add(MakeIssue(TEXT("boundary_edge"), 0));
                }

                int32 CrossedNodes = 0;
                {
                    const McpWireGeometry::FWire Wire(FromPt, ToPt);
                    for (const UEdGraphNode* Obst : AllNodes)
                    {
                        if (Obst == From || Obst == To || Obst->IsA<UK2Node_Knot>())
                        {
                            continue;
                        }
                        const FBox2D& Raw = LocalBoxes[Obst];
                        if (Wire.Crosses(Raw))
                        {
                            ++CrossedNodes;
                        }
                    }
                }

                if (bExec || bDelegate)
                {
                    if (CrossedNodes > 0)
                    {
                        ++Report.WireNodeCrossingCount;
                        Report.Issues.Add(MakeIssue(TEXT("wire_crosses_node"), CrossedNodes));
                    }
                    if (bExec && Delta.X < -64.0)
                    {
                        ++Report.BackwardExecEdgeCount;
                        Report.Issues.Add(MakeIssue(TEXT("backward_exec"), CrossedNodes));
                    }
                    if (bExec && (FMath::Abs(Delta.X) > 960.0 || FMath::Abs(Delta.Y) > 640.0))
                    {
                        ++Report.LongCrossRegionExecCount;
                        Report.Issues.Add(MakeIssue(TEXT("long_exec_span"), CrossedNodes));
                    }
                    if (bDelegate && Length > 1200.0)
                    {
                        ++Report.LongDelegateEdgeCount;
                        Report.Issues.Add(MakeIssue(TEXT("long_delegate_span"), CrossedNodes));
                    }
                }
                else
                {
                    Report.MaxDataEdgeLength = FMath::Max(Report.MaxDataEdgeLength, Length);
                    if (CrossedNodes > 0)
                    {
                        ++Report.DataWireNodeCrossingCount;
                        Report.Issues.Add(MakeIssue(TEXT("data_wire_crosses_node"), CrossedNodes));
                    }
                    if (Length > 600.0)
                    {
                        ++Report.LongDataEdgeCount;
                        Report.Issues.Add(MakeIssue(TEXT("long_data_span"), CrossedNodes));
                    }
                }
            }
        }
    }

    Report.Issues.StableSort([](const FEdgeIssue& A, const FEdgeIssue& B)
    {
        if (A.CrossedNodeCount != B.CrossedNodeCount)
        {
            return A.CrossedNodeCount > B.CrossedNodeCount;
        }
        return A.Length > B.Length;
    });

    // 3b. Logical end-to-end edge metrics (folding intermediate reroute knots into one polyline).
    for (const UEdGraphNode* From : AllNodes)
    {
        if (!From || From->IsA<UK2Node_Knot>())
        {
            continue;
        }
        const McpRuled::FShape& FromShape = Shapes[From];
        for (const UEdGraphPin* OutPin : From->Pins)
        {
            if (!IsShownPin(*From, OutPin) || OutPin->Direction != EGPD_Output)
            {
                continue;
            }
            const bool bExec = OutPin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
            const bool bDelegate = IsDelegatePin(OutPin);
            const FString EdgeType = bExec ? TEXT("exec") : (bDelegate ? TEXT("delegate") : TEXT("data"));
            const FVector2D FromPt = PinAnchorPoint(*From, *OutPin, FromShape);

            TFunction<void(const UEdGraphPin*, TArray<FVector2D>&, TSet<const UEdGraphNode*>&)> TraceLogical;
            TraceLogical = [&](const UEdGraphPin* CurrentInPin, TArray<FVector2D>& Poly, TSet<const UEdGraphNode*>& VisitedKnots)
            {
                const UEdGraphNode* TargetNode = CurrentInPin ? CurrentInPin->GetOwningNode() : nullptr;
                if (!TargetNode || TargetNode == From || !LocalBoxes.Contains(TargetNode))
                {
                    return;
                }
                if (const UK2Node_Knot* Knot = Cast<UK2Node_Knot>(TargetNode))
                {
                    if (VisitedKnots.Contains(Knot))
                    {
                        return;
                    }
                    VisitedKnots.Add(Knot);
                    const FVector2D KnotCenter = LocalBoxes[Knot].GetCenter();
                    Poly.Add(KnotCenter);
                    if (const UEdGraphPin* KnotOut = Knot->GetOutputPin())
                    {
                        for (const UEdGraphPin* NextIn : KnotOut->LinkedTo)
                        {
                            TraceLogical(NextIn, Poly, VisitedKnots);
                        }
                    }
                    Poly.Pop(EAllowShrinking::No);
                    VisitedKnots.Remove(Knot);
                    return;
                }
                if (!InScope(From) && !InScope(TargetNode))
                {
                    return;
                }
                const FVector2D ToPt = PinAnchorPoint(*TargetNode, *CurrentInPin, Shapes[TargetNode]);
                Poly.Add(ToPt);

                const double DirectLength = (ToPt - FromPt).Size();
                double TotalPathLength = 0.0;
                int32 Reversals = 0;
                int32 PrevSignX = 0;
                int32 PrevSignY = 0;
                for (int32 Seg = 0; Seg + 1 < Poly.Num(); ++Seg)
                {
                    const FVector2D SegDelta = Poly[Seg + 1] - Poly[Seg];
                    TotalPathLength += SegDelta.Size();
                    const int32 SignX = FMath::Abs(SegDelta.X) > 12.0 ? (SegDelta.X > 0.0 ? 1 : -1) : 0;
                    const int32 SignY = FMath::Abs(SegDelta.Y) > 12.0 ? (SegDelta.Y > 0.0 ? 1 : -1) : 0;
                    if (SignX != 0 && PrevSignX != 0 && SignX != PrevSignX)
                    {
                        ++Reversals;
                    }
                    if (SignY != 0 && PrevSignY != 0 && SignY != PrevSignY)
                    {
                        ++Reversals;
                    }
                    if (SignX != 0) { PrevSignX = SignX; }
                    if (SignY != 0) { PrevSignY = SignY; }
                }
                const double DetourLength = FMath::Max(0.0, TotalPathLength - DirectLength);
                const int32 KnotCount = FMath::Max(0, Poly.Num() - 2);
                if (!bExec && !bDelegate)
                {
                    Report.MaxLogicalDataPathLength = FMath::Max(Report.MaxLogicalDataPathLength, TotalPathLength);
                    Report.TotalDataReversalCount += Reversals;
                    if (TotalPathLength > 900.0 || DetourLength > 240.0 || Reversals > 0)
                    {
                        ++Report.LogicalLongDataEdgeCount;
                    }
                }
                if (TotalPathLength > 750.0 || DetourLength > 120.0 || Reversals > 0)
                {
                    FLogicalEdgeMetric Metric;
                    Metric.EdgeType = EdgeType;
                    Metric.FromGuid = From->NodeGuid.ToString();
                    Metric.FromTitle = From->GetNodeTitle(ENodeTitleType::ListView).ToString();
                    Metric.FromPin = OutPin->PinName.ToString();
                    Metric.ToGuid = TargetNode->NodeGuid.ToString();
                    Metric.ToTitle = TargetNode->GetNodeTitle(ENodeTitleType::ListView).ToString();
                    Metric.ToPin = CurrentInPin->PinName.ToString();
                    Metric.DirectLength = DirectLength;
                    Metric.TotalPathLength = TotalPathLength;
                    Metric.DetourLength = DetourLength;
                    Metric.KnotCount = KnotCount;
                    Metric.ReversalCount = Reversals;
                    Report.WorstLogicalEdges.Add(MoveTemp(Metric));
                }
                Poly.Pop(EAllowShrinking::No);
            };

            TArray<FVector2D> Poly;
            Poly.Add(FromPt);
            TSet<const UEdGraphNode*> VisitedKnots;
            for (const UEdGraphPin* NextIn : OutPin->LinkedTo)
            {
                TraceLogical(NextIn, Poly, VisitedKnots);
            }
        }
    }
    Report.WorstLogicalEdges.StableSort([](const FLogicalEdgeMetric& A, const FLogicalEdgeMetric& B)
    {
        if (A.ReversalCount != B.ReversalCount)
        {
            return A.ReversalCount > B.ReversalCount;
        }
        if (!FMath::IsNearlyEqual(A.DetourLength, B.DetourLength, 1.0))
        {
            return A.DetourLength > B.DetourLength;
        }
        return A.TotalPathLength > B.TotalPathLength;
    });
    if (Report.WorstLogicalEdges.Num() > 15)
    {
        Report.WorstLogicalEdges.SetNum(15);
    }

    // 4. Unused pure node groups.
    const TArray<TArray<UEdGraphNode*>> Unused = FindUnusedPureGroups(Graph);
    for (const TArray<UEdGraphNode*>& Group : Unused)
    {
        TArray<FString> Ids;
        Ids.Reserve(Group.Num());
        for (const UEdGraphNode* Node : Group)
        {
            Ids.Add(Node->NodeGuid.ToString());
        }
        Report.UnusedPureGroups.Add(MoveTemp(Ids));
    }

    return Report;
}

bool ShiftBlockClearOfObstacles(UEdGraph* Graph, const TArray<UEdGraphNode*>& Listed,
                                const TMap<const UEdGraphNode*, FBox2D>& BeforeBoxes,
                                const TArray<FCommentGroup>& Comments, int32& OutObstacleHits)
{
    OutObstacleHits = 0;
    const TSet<UEdGraphNode*> ListedSet(Listed);
    constexpr double Pad = 24.0;
    TArray<FBox2D> Obstacles;
    for (const TPair<const UEdGraphNode*, FBox2D>& Entry : BeforeBoxes)
    {
        if (Entry.Key && !ListedSet.Contains(const_cast<UEdGraphNode*>(Entry.Key)) && Entry.Value.bIsValid)
        {
            Obstacles.Add(Entry.Value.ExpandBy(Pad));
        }
    }
    for (const FCommentGroup& Group : Comments)
    {
        bool bOwnsListed = false;
        for (UEdGraphNode* Member : Group.Members)
        {
            if (ListedSet.Contains(Member))
            {
                bOwnsListed = true;
                break;
            }
        }
        if (!bOwnsListed && Group.OriginalBounds.bIsValid)
        {
            Obstacles.Add(Group.OriginalBounds.ExpandBy(Pad));
        }
    }
    if (Obstacles.Num() == 0)
    {
        return true;
    }

    const TMap<const UEdGraphNode*, FBox2D> Solved = MeasureNodeBoxes(Graph);
    TArray<FBox2D> Block;
    for (UEdGraphNode* Node : Listed)
    {
        if (const FBox2D* Box = Solved.Find(Node))
        {
            Block.Add(*Box);
        }
    }
    auto Hits = [&](const FVector2D& Offset) -> int32
    {
        int32 Count = 0;
        for (const FBox2D& Box : Block)
        {
            const FBox2D Moved(Box.Min + Offset, Box.Max + Offset);
            for (const FBox2D& Obstacle : Obstacles)
            {
                if (Moved.Intersect(Obstacle))
                {
                    ++Count;
                }
            }
        }
        return Count;
    };
    OutObstacleHits = Hits(FVector2D::ZeroVector);
    if (OutObstacleHits == 0)
    {
        return true;
    }
    constexpr double Step = 32.0;
    for (int32 K = 1; K <= 256; ++K)
    {
        for (const FVector2D& Dir : {FVector2D(0.0, 1.0), FVector2D(1.0, 0.0), FVector2D(0.0, -1.0)})
        {
            const FVector2D Offset = Dir * (Step * K);
            if (Hits(Offset) == 0)
            {
                for (UEdGraphNode* Node : Listed)
                {
                    Node->NodePosX += FMath::RoundToInt(Offset.X);
                    Node->NodePosY += FMath::RoundToInt(Offset.Y);
                }
                return true;
            }
        }
    }
    return false;
}
} // namespace McpGraphLayoutDiag
