#include "Foundation/GraphLayout/McpRuled.h"
#include "Foundation/GraphLayout/McpGraphLayoutDiagnostics.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_CallArrayFunction.h"
#include "K2Node_GetArrayItem.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Knot.h"
#include "K2Node_Self.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Components/SplineComponent.h"
#include "Kismet/KismetArrayLibrary.h"
#include "Kismet/KismetMathLibrary.h"
#include "NodeFactory.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "SGraphNode.h"
#include "Framework/Application/SlateApplication.h"
#include "Kismet/KismetInputLibrary.h"
#include "K2Node_CallFunction.h"
#include "SGraphPin.h"
#include "Layout/ArrangedChildren.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMcpRuledGeometryTest, "EngineWire.Foundation.GraphLayout.Geometry",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpRuledGeometryTest::RunTest(const FString& Parameters)
{
    if (!FSlateApplication::IsInitialized())
    {
        AddError(TEXT("Slate is required for the rendered Blueprint geometry regression."));
        return false;
    }
    UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), GetTransientPackage(),
        MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("LayoutGeometryTest")),
        BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
    UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("Geometry"),
        UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
    Blueprint->UbergraphPages.Add(Graph);
    for (const FName Function : {FName(TEXT("Array_Length")), FName(TEXT("Array_Swap"))})
    {
        UK2Node_CallArrayFunction* Node = NewObject<UK2Node_CallArrayFunction>(Graph);
        Node->SetFromFunction(UKismetArrayLibrary::StaticClass()->FindFunctionByName(Function));
        Node->AllocateDefaultPins();
        Graph->Nodes.Add(Node);
        const TSharedPtr<SGraphNode> Widget = FNodeFactory::CreateNodeWidget(Node);
        if (!TestTrue(TEXT("native node widget exists"), Widget.IsValid())) { continue; }
        Widget->SlatePrepass(1.0f);
        const FVector2D NativeSize = Widget->GetDesiredSize();
        const McpRuled::FShape Shape = McpRuled::EstimateShape(*Node);
        if (UEdGraphPin* Exec = Node->FindPin(UEdGraphSchema_K2::PN_Execute))
        {
            const TSharedPtr<SGraphPin> ExecWidget = Widget->FindWidgetForPin(Exec);
            bool bFoundExec = false;
            TFunction<void(const TSharedRef<SWidget>&, const FGeometry&)> Check;
            Check = [&](const TSharedRef<SWidget>& Child, const FGeometry& At)
            {
                if (&Child.Get() == ExecWidget.Get())
                {
                    const double NativeY = At.LocalToAbsolute(FVector2D(0.0, At.GetLocalSize().Y * 0.5f)).Y;
                    TestTrue(TEXT("exec offset matches the actual native pin row"), FMath::IsNearlyEqual(static_cast<double>(Shape.ExecIn), NativeY, 0.5));
                    bFoundExec = true;
                    return;
                }
                FArrangedChildren Children(EVisibility::Visible);
                Child->ArrangeChildren(At, Children);
                for (int32 Index = 0; Index < Children.Num(); ++Index) { Check(Children[Index].Widget, Children[Index].Geometry); }
            };
            Check(Widget.ToSharedRef(), FGeometry::MakeRoot(NativeSize, FSlateLayoutTransform()));
            TestTrue(TEXT("native exec pin was measured"), bFoundExec);
        }
        TestTrue(*FString::Printf(TEXT("%s width contains its actual Slate body: %.1f >= %.1f"),
            *Function.ToString(), Shape.Width, NativeSize.X), FMath::IsNearlyEqual(static_cast<double>(Shape.Width), NativeSize.X, 1.0));
        TestTrue(*FString::Printf(TEXT("%s height contains its actual Slate body: %.1f >= %.1f"),
            *Function.ToString(), Shape.Height, NativeSize.Y), FMath::IsNearlyEqual(static_cast<double>(Shape.Height), NativeSize.Y, 1.0));
    }
    // Native FKey widgets normalize defaults during construction; measurement must isolate those writes.
    {
        UK2Node_CallFunction* Node = NewObject<UK2Node_CallFunction>(Graph);
        Node->SetFromFunction(UKismetInputLibrary::StaticClass()->FindFunctionByName(TEXT("EqualEqual_KeyKey")));
        Node->AllocateDefaultPins();
        Graph->Nodes.Add(Node);
        UEdGraphPin* Key = Node->FindPin(TEXT("A"));
        if (TestNotNull(TEXT("FKey regression input exists"), Key))
        {
            Key->DefaultValue = TEXT("EngineWire_Invalid_Test_Key");
            Key->AutogeneratedDefaultValue = TEXT("");
            const McpRuled::FShape Shape = McpRuled::EstimateShape(*Node);
            TestTrue(TEXT("FKey measurement produced a shape"), Shape.Width > 0.0f);
            TestEqual(TEXT("measurement never normalizes the original key default"), Key->DefaultValue, FString(TEXT("EngineWire_Invalid_Test_Key")));
            TestEqual(TEXT("measurement never changes autogenerated defaults"), Key->AutogeneratedDefaultValue, FString());
        }
    }
    // Adjacent Sequence outputs converging on one return share their corridor knots rather than collide.
    {
        UEdGraph* Routing = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("Routing"),
            UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        Blueprint->UbergraphPages.Add(Routing);
        UK2Node_ExecutionSequence* Sequence = NewObject<UK2Node_ExecutionSequence>(Routing);
        UK2Node_ExecutionSequence* Body = NewObject<UK2Node_ExecutionSequence>(Routing);
        UK2Node_FunctionResult* Return = NewObject<UK2Node_FunctionResult>(Routing);
        TArray<UEdGraphNode*> Nodes = {Sequence, Body, Return};
        for (UEdGraphNode* Node : Nodes) { Node->CreateNewGuid(); Node->AllocateDefaultPins(); Routing->Nodes.Add(Node); }
        Sequence->AddInputPin();
        Sequence->GetThenPinGivenIndex(0)->MakeLinkTo(Body->FindPin(UEdGraphSchema_K2::PN_Execute));
        UEdGraphPin* ReturnPin = Return->FindPin(UEdGraphSchema_K2::PN_Execute);
        Sequence->GetThenPinGivenIndex(1)->MakeLinkTo(ReturnPin);
        Sequence->GetThenPinGivenIndex(2)->MakeLinkTo(ReturnPin);
        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = false;
        const FVector2D Origin = FVector2D::ZeroVector;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(Routing, Nodes, &Origin, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("adjacent converging outputs layout without knot collision: %s"), *Failure), Failure.IsEmpty());
        TestEqual(TEXT("adjacent outputs share two corridor knots"), Added.Num(), 2);
        const TArray<UEdGraphPin*>& A = Sequence->GetThenPinGivenIndex(1)->LinkedTo;
        const TArray<UEdGraphPin*>& B = Sequence->GetThenPinGivenIndex(2)->LinkedTo;
        TestTrue(TEXT("both execution outputs still reach the common corridor"), A.Num() == 1 && B.Num() == 1 && A[0] == B[0]);
        TestEqual(TEXT("common corridor still reaches the result"), ReturnPin->LinkedTo.Num(), 1);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMcpRuledLocalizationTest, "EngineWire.Foundation.GraphLayout.Localization",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMcpRuledLocalizationTest::RunTest(const FString& Parameters)
{
    UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), GetTransientPackage(),
        MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("LayoutLocalizationTest")),
        BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
    const FEdGraphPinType DoubleType(UEdGraphSchema_K2::PC_Real, UEdGraphSchema_K2::PC_Double, nullptr, EPinContainerType::None, false, FEdGraphTerminalType());
    const FEdGraphPinType ActorType(UEdGraphSchema_K2::PC_Object, NAME_None, AActor::StaticClass(), EPinContainerType::None, false, FEdGraphTerminalType());
    FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("SinkDouble"), DoubleType);
    FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("SinkActor"), ActorType);

    const auto MakeExecDelayChain = [](UEdGraph* Graph, UEdGraphPin* StartExec, int32 Steps, TArray<UEdGraphNode*>& AllNodes) -> UEdGraphPin*
    {
        UEdGraphPin* Tail = StartExec;
        for (int32 Step = 0; Step < Steps; ++Step)
        {
            UK2Node_VariableSet* StepNode = NewObject<UK2Node_VariableSet>(Graph);
            StepNode->CreateNewGuid();
            StepNode->VariableReference.SetSelfMember(TEXT("SinkDouble"));
            Graph->AddNode(StepNode, false, false);
            StepNode->AllocateDefaultPins();
            Tail->MakeLinkTo(StepNode->FindPin(UEdGraphSchema_K2::PN_Execute));
            Tail = StepNode->FindPin(UEdGraphSchema_K2::PN_Then);
            AllNodes.Add(StepNode);
        }
        return Tail;
    };

    // 1. Read-only function input parameter wired across > MaxSharedGetSpan spawns a local getter and compiles/executes identically.
    {
        UEdGraph* FuncGraph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("ParamLocalizeFunc"),
            UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, FuncGraph, true, nullptr);
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : FuncGraph->Nodes)
        {
            Entry = Entry ? Entry : Cast<UK2Node_FunctionEntry>(Node);
        }
        if (!TestNotNull(TEXT("ParamLocalizeFunc entry exists"), Entry)) { return false; }
        Entry->CreateUserDefinedPin(TEXT("Scale"), DoubleType, EGPD_Output);
        UK2Node_FunctionResult* Result = NewObject<UK2Node_FunctionResult>(FuncGraph);
        Result->CreateNewGuid();
        FuncGraph->AddNode(Result, false, false);
        Result->AllocateDefaultPins();
        Result->CreateUserDefinedPin(TEXT("OutValue"), DoubleType, EGPD_Input);
        FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

        TArray<UEdGraphNode*> Nodes = {Entry};
        UEdGraphPin* Tail = MakeExecDelayChain(FuncGraph, Entry->FindPin(UEdGraphSchema_K2::PN_Then), 4, Nodes);
        Tail->MakeLinkTo(Result->FindPin(UEdGraphSchema_K2::PN_Execute));
        Nodes.Add(Result);
        UEdGraphPin* ScalePin = Entry->FindPin(TEXT("Scale"), EGPD_Output);
        UEdGraphPin* OutPin = Result->FindPin(TEXT("OutValue"), EGPD_Input);
        ScalePin->MakeLinkTo(OutPin);

        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        const FVector2D Origin = FVector2D::ZeroVector;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(FuncGraph, Nodes, &Origin, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("function param localization layout succeeds: %s"), *Failure), Failure.IsEmpty());
        TestEqual(TEXT("distant function input spawns one local getter"), Added.Num(), 1);
        const UK2Node_VariableGet* LocalGet = Added.Num() == 1 ? Cast<UK2Node_VariableGet>(Added[0]) : nullptr;
        TestNotNull(TEXT("spawned node is a VariableGet"), LocalGet);
        if (LocalGet)
        {
            TestTrue(TEXT("spawned getter is local scope"), LocalGet->VariableReference.IsLocalScope());
            TestEqual(TEXT("spawned getter reads Scale"), LocalGet->GetVarName(), FName(TEXT("Scale")));
            TestTrue(TEXT("spawned getter sits near Return instead of Entry"), LocalGet->NodePosX > Result->NodePosX - 400);
            TestTrue(TEXT("OutValue is fed by the localized getter"), OutPin->LinkedTo.Num() == 1 && OutPin->LinkedTo[0]->GetOwningNode() == LocalGet);
        }
        FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave);
        TestTrue(TEXT("Blueprint with localized function parameter compiles"), Blueprint->Status != BS_Error);
        if (UFunction* Func = Blueprint->GeneratedClass ? Blueprint->GeneratedClass->FindFunctionByName(TEXT("ParamLocalizeFunc")) : nullptr)
        {
            struct FArgs { double Scale = 0.0; double OutValue = 0.0; };
            FArgs Args;
            Args.Scale = 3.5;
            Blueprint->GeneratedClass->GetDefaultObject()->ProcessEvent(Func, &Args);
            TestTrue(TEXT("localized function parameter preserves runtime value"), FMath::IsNearlyEqual(Args.OutValue, 3.5));
        }
    }

    // 2. Mutated function input parameter (written by VariableSet) must NOT be localized.
    {
        UEdGraph* FuncGraph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("MutatedParamFunc"),
            UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, FuncGraph, true, nullptr);
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : FuncGraph->Nodes)
        {
            Entry = Entry ? Entry : Cast<UK2Node_FunctionEntry>(Node);
        }
        if (!TestNotNull(TEXT("MutatedParamFunc entry exists"), Entry)) { return false; }
        Entry->CreateUserDefinedPin(TEXT("Scale"), DoubleType, EGPD_Output);
        UK2Node_FunctionResult* Result = NewObject<UK2Node_FunctionResult>(FuncGraph);
        Result->CreateNewGuid();
        FuncGraph->AddNode(Result, false, false);
        Result->AllocateDefaultPins();
        Result->CreateUserDefinedPin(TEXT("OutValue"), DoubleType, EGPD_Input);
        FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

        UK2Node_VariableSet* SetScale = NewObject<UK2Node_VariableSet>(FuncGraph);
        SetScale->CreateNewGuid();
        SetScale->VariableReference.SetLocalMember(TEXT("Scale"), FuncGraph->GetName(), FGuid());
        FuncGraph->AddNode(SetScale, false, false);
        SetScale->AllocateDefaultPins();

        TArray<UEdGraphNode*> Nodes = {Entry, SetScale};
        Entry->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(SetScale->FindPin(UEdGraphSchema_K2::PN_Execute));
        UEdGraphPin* Tail = MakeExecDelayChain(FuncGraph, SetScale->FindPin(UEdGraphSchema_K2::PN_Then), 4, Nodes);
        Tail->MakeLinkTo(Result->FindPin(UEdGraphSchema_K2::PN_Execute));
        Nodes.Add(Result);
        Entry->FindPin(TEXT("Scale"), EGPD_Output)->MakeLinkTo(Result->FindPin(TEXT("OutValue"), EGPD_Input));

        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        const FVector2D Origin = FVector2D::ZeroVector;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(FuncGraph, Nodes, &Origin, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("mutated param layout succeeds: %s"), *Failure), Failure.IsEmpty());
        int32 AddedGetters = 0;
        for (UEdGraphNode* Node : Added) { AddedGetters += Node && Node->IsA<UK2Node_VariableGet>() ? 1 : 0; }
        TestEqual(TEXT("mutated function parameter is never localized"), AddedGetters, 0);
        // Remove the intentionally uncompilable Set-on-input-param graph before compiling later cases.
        FBlueprintEditorUtils::RemoveGraph(Blueprint, FuncGraph, EGraphRemoveFlags::None);
    }

    // 3. Read-only local variable getter is localized; mutated local variable getter is NOT localized.
    {
        UEdGraph* FuncGraph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("LocalVarLocalizeFunc"),
            UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, FuncGraph, true, nullptr);
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : FuncGraph->Nodes)
        {
            Entry = Entry ? Entry : Cast<UK2Node_FunctionEntry>(Node);
        }
        if (!TestNotNull(TEXT("LocalVarLocalizeFunc entry exists"), Entry)) { return false; }
        FBlueprintEditorUtils::AddLocalVariable(Blueprint, FuncGraph, TEXT("ConstGain"), DoubleType, TEXT("2.0"));
        FBlueprintEditorUtils::AddLocalVariable(Blueprint, FuncGraph, TEXT("Accum"), DoubleType, TEXT("1.0"));
        FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Blueprint);

        const FGuid ConstGuid = FBlueprintEditorUtils::FindLocalVariableGuidByName(Blueprint, FuncGraph, TEXT("ConstGain"));
        const FGuid AccumGuid = FBlueprintEditorUtils::FindLocalVariableGuidByName(Blueprint, FuncGraph, TEXT("Accum"));

        UK2Node_VariableGet* GetConst = NewObject<UK2Node_VariableGet>(FuncGraph);
        GetConst->CreateNewGuid();
        GetConst->VariableReference.SetLocalMember(TEXT("ConstGain"), FuncGraph->GetName(), ConstGuid);
        FuncGraph->AddNode(GetConst, false, false);
        GetConst->AllocateDefaultPins();

        UK2Node_VariableGet* GetAccum = NewObject<UK2Node_VariableGet>(FuncGraph);
        GetAccum->CreateNewGuid();
        GetAccum->VariableReference.SetLocalMember(TEXT("Accum"), FuncGraph->GetName(), AccumGuid);
        FuncGraph->AddNode(GetAccum, false, false);
        GetAccum->AllocateDefaultPins();

        UK2Node_VariableSet* SetAccum = NewObject<UK2Node_VariableSet>(FuncGraph);
        SetAccum->CreateNewGuid();
        SetAccum->VariableReference.SetLocalMember(TEXT("Accum"), FuncGraph->GetName(), AccumGuid);
        FuncGraph->AddNode(SetAccum, false, false);
        SetAccum->AllocateDefaultPins();

        const auto MakeSetSink = [&]() -> UK2Node_VariableSet*
        {
            UK2Node_VariableSet* SetSink = NewObject<UK2Node_VariableSet>(FuncGraph);
            SetSink->CreateNewGuid();
            SetSink->VariableReference.SetSelfMember(TEXT("SinkDouble"));
            FuncGraph->AddNode(SetSink, false, false);
            SetSink->AllocateDefaultPins();
            return SetSink;
        };

        UK2Node_VariableSet* NearConst = MakeSetSink();
        UK2Node_VariableSet* NearAccum = MakeSetSink();
        UK2Node_VariableSet* FarConst = MakeSetSink();
        UK2Node_VariableSet* FarAccum = MakeSetSink();

        TArray<UEdGraphNode*> Nodes = {Entry, NearConst, NearAccum, SetAccum, GetConst, GetAccum};
        Entry->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(NearConst->FindPin(UEdGraphSchema_K2::PN_Execute));
        NearConst->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(NearAccum->FindPin(UEdGraphSchema_K2::PN_Execute));
        NearAccum->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(SetAccum->FindPin(UEdGraphSchema_K2::PN_Execute));
        UEdGraphPin* Tail = MakeExecDelayChain(FuncGraph, SetAccum->FindPin(UEdGraphSchema_K2::PN_Then), 4, Nodes);
        Tail->MakeLinkTo(FarConst->FindPin(UEdGraphSchema_K2::PN_Execute));
        FarConst->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(FarAccum->FindPin(UEdGraphSchema_K2::PN_Execute));
        Nodes.Add(FarConst);
        Nodes.Add(FarAccum);

        GetConst->FindPin(TEXT("ConstGain"), EGPD_Output)->MakeLinkTo(NearConst->FindPin(TEXT("SinkDouble"), EGPD_Input));
        GetConst->FindPin(TEXT("ConstGain"), EGPD_Output)->MakeLinkTo(FarConst->FindPin(TEXT("SinkDouble"), EGPD_Input));
        GetAccum->FindPin(TEXT("Accum"), EGPD_Output)->MakeLinkTo(NearAccum->FindPin(TEXT("SinkDouble"), EGPD_Input));
        GetAccum->FindPin(TEXT("Accum"), EGPD_Output)->MakeLinkTo(FarAccum->FindPin(TEXT("SinkDouble"), EGPD_Input));

        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        const FVector2D Origin = FVector2D::ZeroVector;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(FuncGraph, Nodes, &Origin, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("local variable localization layout succeeds: %s"), *Failure), Failure.IsEmpty());
        int32 ConstCopies = 0;
        int32 AccumCopies = 0;
        for (UEdGraphNode* Node : Added)
        {
            if (const UK2Node_VariableGet* Copy = Cast<UK2Node_VariableGet>(Node))
            {
                ConstCopies += Copy->GetVarName() == TEXT("ConstGain") ? 1 : 0;
                AccumCopies += Copy->GetVarName() == TEXT("Accum") ? 1 : 0;
            }
        }
        TestEqual(TEXT("read-only local variable getter is localized"), ConstCopies, 1);
        TestEqual(TEXT("mutated local variable getter is not localized"), AccumCopies, 0);
        FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave);
        TestTrue(TEXT("Blueprint with localized local variable compiles"), Blueprint->Status != BS_Error);
    }

    // 4. UK2Node_Self shared across distant consumers is localized cleanly.
    {
        UEdGraph* FuncGraph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("SelfLocalizeFunc"),
            UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, FuncGraph, true, nullptr);
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : FuncGraph->Nodes)
        {
            Entry = Entry ? Entry : Cast<UK2Node_FunctionEntry>(Node);
        }
        if (!TestNotNull(TEXT("SelfLocalizeFunc entry exists"), Entry)) { return false; }

        UK2Node_Self* SelfNode = NewObject<UK2Node_Self>(FuncGraph);
        SelfNode->CreateNewGuid();
        FuncGraph->AddNode(SelfNode, false, false);
        SelfNode->AllocateDefaultPins();

        const auto MakeSetActor = [&]() -> UK2Node_VariableSet*
        {
            UK2Node_VariableSet* SetActor = NewObject<UK2Node_VariableSet>(FuncGraph);
            SetActor->CreateNewGuid();
            SetActor->VariableReference.SetSelfMember(TEXT("SinkActor"));
            FuncGraph->AddNode(SetActor, false, false);
            SetActor->AllocateDefaultPins();
            return SetActor;
        };

        UK2Node_VariableSet* NearSet = MakeSetActor();
        UK2Node_VariableSet* FarSet = MakeSetActor();

        TArray<UEdGraphNode*> Nodes = {Entry, NearSet, SelfNode};
        Entry->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(NearSet->FindPin(UEdGraphSchema_K2::PN_Execute));
        UEdGraphPin* Tail = MakeExecDelayChain(FuncGraph, NearSet->FindPin(UEdGraphSchema_K2::PN_Then), 4, Nodes);
        Tail->MakeLinkTo(FarSet->FindPin(UEdGraphSchema_K2::PN_Execute));
        Nodes.Add(FarSet);

        UEdGraphPin* SelfOut = SelfNode->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Output);
        SelfOut->MakeLinkTo(NearSet->FindPin(TEXT("SinkActor"), EGPD_Input));
        SelfOut->MakeLinkTo(FarSet->FindPin(TEXT("SinkActor"), EGPD_Input));

        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        const FVector2D Origin = FVector2D::ZeroVector;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(FuncGraph, Nodes, &Origin, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("Self localization layout succeeds: %s"), *Failure), Failure.IsEmpty());
        int32 SelfCopies = 0;
        for (UEdGraphNode* Node : Added) { SelfCopies += Node && Node->GetClass() == UK2Node_Self::StaticClass() ? 1 : 0; }
        TestEqual(TEXT("distant Self consumer receives a localized Self node"), SelfCopies, 1);
        FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave);
        TestTrue(TEXT("Blueprint with localized Self compiles"), Blueprint->Status != BS_Error);
    }

    // 5. Zero-arg native const BlueprintPure member getter (Spline -> GetSplineLength) is localized together with its target getter.
    {
        const FEdGraphPinType SplineType(UEdGraphSchema_K2::PC_Object, NAME_None, USplineComponent::StaticClass(), EPinContainerType::None, false, FEdGraphTerminalType());
        const FEdGraphPinType VectorType(UEdGraphSchema_K2::PC_Struct, NAME_None, TBaseStructure<FVector>::Get(), EPinContainerType::None, false, FEdGraphTerminalType());
        const FEdGraphPinType FloatType(UEdGraphSchema_K2::PC_Real, UEdGraphSchema_K2::PC_Float, nullptr, EPinContainerType::None, false, FEdGraphTerminalType());
        FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("TestSpline"), SplineType);
        FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("SinkVector"), VectorType);
        FBlueprintEditorUtils::AddMemberVariable(Blueprint, TEXT("SinkFloat"), FloatType);
        FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave);

        UEdGraph* FuncGraph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("ConstPureGetterFunc"),
            UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, FuncGraph, true, nullptr);
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : FuncGraph->Nodes)
        {
            Entry = Entry ? Entry : Cast<UK2Node_FunctionEntry>(Node);
        }
        if (!TestNotNull(TEXT("ConstPureGetterFunc entry exists"), Entry)) { return false; }

        UK2Node_VariableGet* GetSpline = NewObject<UK2Node_VariableGet>(FuncGraph);
        GetSpline->CreateNewGuid();
        GetSpline->VariableReference.SetSelfMember(TEXT("TestSpline"));
        FuncGraph->AddNode(GetSpline, false, false);
        GetSpline->AllocateDefaultPins();

        UK2Node_CallFunction* GetLength = NewObject<UK2Node_CallFunction>(FuncGraph);
        GetLength->CreateNewGuid();
        GetLength->SetFromFunction(USplineComponent::StaticClass()->FindFunctionByName(TEXT("GetSplineLength")));
        FuncGraph->AddNode(GetLength, false, false);
        GetLength->AllocateDefaultPins();
        TestTrue(TEXT("GetSplineLength is pure"), GetLength->IsNodePure());
        TestNotNull(TEXT("GetSpline resolves property"), GetSpline->GetPropertyForVariable());
        GetSpline->FindPin(TEXT("TestSpline"), EGPD_Output)->MakeLinkTo(GetLength->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input));

        // Also include a parameterized const call (GetLocationAtDistanceAlongSpline) and a static math call (Multiply_DoubleDouble)
        // to verify neither is ever auto-duplicated.
        UK2Node_CallFunction* GetLocAtDist = NewObject<UK2Node_CallFunction>(FuncGraph);
        GetLocAtDist->CreateNewGuid();
        GetLocAtDist->SetFromFunction(USplineComponent::StaticClass()->FindFunctionByName(TEXT("GetLocationAtDistanceAlongSpline")));
        FuncGraph->AddNode(GetLocAtDist, false, false);
        GetLocAtDist->AllocateDefaultPins();
        GetSpline->FindPin(TEXT("TestSpline"), EGPD_Output)->MakeLinkTo(GetLocAtDist->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input));

        UK2Node_CallFunction* StaticMul = NewObject<UK2Node_CallFunction>(FuncGraph);
        StaticMul->CreateNewGuid();
        StaticMul->SetFromFunction(UKismetMathLibrary::StaticClass()->FindFunctionByName(TEXT("Multiply_DoubleDouble")));
        FuncGraph->AddNode(StaticMul, false, false);
        StaticMul->AllocateDefaultPins();

        const auto MakeSetVar = [&](const FName VarName) -> UK2Node_VariableSet*
        {
            UK2Node_VariableSet* Node = NewObject<UK2Node_VariableSet>(FuncGraph);
            Node->CreateNewGuid();
            Node->VariableReference.SetSelfMember(VarName);
            FuncGraph->AddNode(Node, false, false);
            Node->AllocateDefaultPins();
            return Node;
        };

        UK2Node_VariableSet* NearLen = MakeSetVar(TEXT("SinkFloat"));
        UK2Node_VariableSet* NearLoc = MakeSetVar(TEXT("SinkVector"));
        UK2Node_VariableSet* NearMul = MakeSetVar(TEXT("SinkDouble"));
        UK2Node_VariableSet* FarLen = MakeSetVar(TEXT("SinkFloat"));
        UK2Node_VariableSet* FarLoc = MakeSetVar(TEXT("SinkVector"));
        UK2Node_VariableSet* FarMul = MakeSetVar(TEXT("SinkDouble"));

        TArray<UEdGraphNode*> Nodes = {Entry, NearLen, NearLoc, NearMul, GetSpline, GetLength, GetLocAtDist, StaticMul};
        Entry->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(NearLen->FindPin(UEdGraphSchema_K2::PN_Execute));
        NearLen->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(NearLoc->FindPin(UEdGraphSchema_K2::PN_Execute));
        NearLoc->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(NearMul->FindPin(UEdGraphSchema_K2::PN_Execute));
        UEdGraphPin* Tail = MakeExecDelayChain(FuncGraph, NearMul->FindPin(UEdGraphSchema_K2::PN_Then), 4, Nodes);
        Tail->MakeLinkTo(FarLen->FindPin(UEdGraphSchema_K2::PN_Execute));
        FarLen->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(FarLoc->FindPin(UEdGraphSchema_K2::PN_Execute));
        FarLoc->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(FarMul->FindPin(UEdGraphSchema_K2::PN_Execute));
        Nodes.Add(FarLen);
        Nodes.Add(FarLoc);
        Nodes.Add(FarMul);

        UEdGraphPin* NearLenIn = NearLen->FindPin(TEXT("SinkFloat"), EGPD_Input);
        UEdGraphPin* FarLenIn = FarLen->FindPin(TEXT("SinkFloat"), EGPD_Input);
        TestNotNull(TEXT("NearLen SinkFloat input pin exists"), NearLenIn);
        TestNotNull(TEXT("FarLen SinkFloat input pin exists"), FarLenIn);
        GetLength->GetReturnValuePin()->MakeLinkTo(NearLenIn);
        GetLength->GetReturnValuePin()->MakeLinkTo(FarLenIn);
        GetLocAtDist->GetReturnValuePin()->MakeLinkTo(NearLoc->FindPin(TEXT("SinkVector"), EGPD_Input));
        GetLocAtDist->GetReturnValuePin()->MakeLinkTo(FarLoc->FindPin(TEXT("SinkVector"), EGPD_Input));
        StaticMul->GetReturnValuePin()->MakeLinkTo(NearMul->FindPin(TEXT("SinkDouble"), EGPD_Input));
        StaticMul->GetReturnValuePin()->MakeLinkTo(FarMul->FindPin(TEXT("SinkDouble"), EGPD_Input));

        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        const FVector2D Origin = FVector2D::ZeroVector;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(FuncGraph, Nodes, &Origin, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("const pure getter localization layout succeeds: %s"), *Failure), Failure.IsEmpty());
        TestTrue(*FString::Printf(TEXT("FarLen is far right of GetLength (%d vs %d)"), FarLen->NodePosX, GetLength->NodePosX),
            FarLen->NodePosX - GetLength->NodePosX >= 768);

        int32 LenCopies = 0;
        int32 LocCopies = 0;
        int32 MulCopies = 0;
        int32 SplineGetCopies = 0;
        for (UEdGraphNode* Node : Added)
        {
            if (const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node))
            {
                const FName FuncName = Call->GetTargetFunction() ? Call->GetTargetFunction()->GetFName() : NAME_None;
                LenCopies += FuncName == TEXT("GetSplineLength") ? 1 : 0;
                LocCopies += FuncName == TEXT("GetLocationAtDistanceAlongSpline") ? 1 : 0;
                MulCopies += FuncName == TEXT("Multiply_DoubleDouble") ? 1 : 0;
                if (FuncName == TEXT("GetSplineLength"))
                {
                    UEdGraphPin* SelfIn = Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);
                    TestTrue(TEXT("cloned GetSplineLength receives its own cloned Get Spline target"),
                        SelfIn && SelfIn->LinkedTo.Num() == 1 && SelfIn->LinkedTo[0]->GetOwningNode() != GetSpline &&
                        SelfIn->LinkedTo[0]->GetOwningNode()->IsA<UK2Node_VariableGet>());
                }
            }
            else if (const UK2Node_VariableGet* Get = Cast<UK2Node_VariableGet>(Node))
            {
                SplineGetCopies += Get->GetVarName() == TEXT("TestSpline") ? 1 : 0;
            }
        }
        TestEqual(TEXT("zero-arg native const pure getter (GetSplineLength) is localized"), LenCopies, 1);
        TestTrue(TEXT("GetSplineLength target getter (TestSpline) is also localized"), SplineGetCopies >= 1);
        TestEqual(TEXT("parameterized const pure call (GetLocationAtDistanceAlongSpline) is never duplicated"), LocCopies, 0);
        TestEqual(TEXT("static math function (Multiply_DoubleDouble) is never duplicated"), MulCopies, 0);
        FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave);
        TestTrue(TEXT("Blueprint with localized const pure getter compiles"), Blueprint->Status != BS_Error);
    }
    // Shared BreakVector fed by a read-only member getter is localized as a pair near distant readers
    // (sharing one cloned BreakVector for both X and Y in the same cluster) and preserves the semantic topology fingerprint.
    {
        UBlueprint* BreakBP = FKismetEditorUtilities::CreateBlueprint(
            AActor::StaticClass(), GetTransientPackage(), TEXT("BP_McpRuledBreakVectorTest"),
            BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
        TestNotNull(TEXT("BreakVector test Blueprint created"), BreakBP);
        if (!BreakBP) { return false; }

        FEdGraphPinType VecType;
        VecType.PinCategory = UEdGraphSchema_K2::PC_Struct;
        VecType.PinSubCategoryObject = TBaseStructure<FVector>::Get();
        FBlueprintEditorUtils::AddMemberVariable(BreakBP, TEXT("BoxExtent"), VecType);
        FEdGraphPinType RealType;
        RealType.PinCategory = UEdGraphSchema_K2::PC_Real;
        RealType.PinSubCategory = UEdGraphSchema_K2::PC_Double;
        FBlueprintEditorUtils::AddMemberVariable(BreakBP, TEXT("SinkX"), RealType);
        FBlueprintEditorUtils::AddMemberVariable(BreakBP, TEXT("SinkY"), RealType);
        FBlueprintEditorUtils::AddMemberVariable(BreakBP, TEXT("SinkDouble"), RealType);

        UEdGraph* FuncGraph = FBlueprintEditorUtils::CreateNewGraph(
            BreakBP, TEXT("TestBreakVectorLocalization"), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UFunction>(BreakBP, FuncGraph, true, static_cast<UFunction*>(nullptr));
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : FuncGraph->Nodes)
        {
            if (UK2Node_FunctionEntry* Found = Cast<UK2Node_FunctionEntry>(Node)) { Entry = Found; break; }
        }
        TestNotNull(TEXT("BreakVector function entry exists"), Entry);
        if (!Entry) { return false; }

        UK2Node_VariableGet* GetExtent = NewObject<UK2Node_VariableGet>(FuncGraph);
        GetExtent->CreateNewGuid();
        GetExtent->VariableReference.SetSelfMember(TEXT("BoxExtent"));
        FuncGraph->AddNode(GetExtent, false, false);
        GetExtent->AllocateDefaultPins();

        UK2Node_CallFunction* BreakVec = NewObject<UK2Node_CallFunction>(FuncGraph);
        BreakVec->CreateNewGuid();
        BreakVec->SetFromFunction(UKismetMathLibrary::StaticClass()->FindFunctionByName(TEXT("BreakVector")));
        FuncGraph->AddNode(BreakVec, false, false);
        BreakVec->AllocateDefaultPins();
        GetExtent->FindPin(TEXT("BoxExtent"), EGPD_Output)->MakeLinkTo(BreakVec->FindPin(TEXT("InVec"), EGPD_Input));

        const auto MakeSetDouble = [&](const FName VarName) -> UK2Node_VariableSet*
        {
            UK2Node_VariableSet* Node = NewObject<UK2Node_VariableSet>(FuncGraph);
            Node->CreateNewGuid();
            Node->VariableReference.SetSelfMember(VarName);
            FuncGraph->AddNode(Node, false, false);
            Node->AllocateDefaultPins();
            return Node;
        };
        UK2Node_VariableSet* NearX = MakeSetDouble(TEXT("SinkX"));
        UK2Node_VariableSet* FarX = MakeSetDouble(TEXT("SinkX"));
        UK2Node_VariableSet* FarY = MakeSetDouble(TEXT("SinkY"));

        TArray<UEdGraphNode*> Nodes = {Entry, NearX, GetExtent, BreakVec};
        Entry->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(NearX->FindPin(UEdGraphSchema_K2::PN_Execute));
        UEdGraphPin* Tail = MakeExecDelayChain(FuncGraph, NearX->FindPin(UEdGraphSchema_K2::PN_Then), 4, Nodes);
        Tail->MakeLinkTo(FarX->FindPin(UEdGraphSchema_K2::PN_Execute));
        FarX->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(FarY->FindPin(UEdGraphSchema_K2::PN_Execute));
        Nodes.Add(FarX);
        Nodes.Add(FarY);

        BreakVec->FindPin(TEXT("X"), EGPD_Output)->MakeLinkTo(NearX->FindPin(TEXT("SinkX"), EGPD_Input));
        BreakVec->FindPin(TEXT("X"), EGPD_Output)->MakeLinkTo(FarX->FindPin(TEXT("SinkX"), EGPD_Input));
        BreakVec->FindPin(TEXT("Y"), EGPD_Output)->MakeLinkTo(FarY->FindPin(TEXT("SinkY"), EGPD_Input));

        const TArray<FString> BeforeFingerprint = McpGraphLayoutDiag::BuildSemanticTopologyFingerprint(FuncGraph);
        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        const FVector2D Origin = FVector2D::ZeroVector;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(FuncGraph, Nodes, &Origin, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("BreakVector localization layout succeeds: %s"), *Failure), Failure.IsEmpty());

        int32 BreakCopies = 0;
        int32 ExtentGetCopies = 0;
        for (UEdGraphNode* Node : Added)
        {
            if (const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node))
            {
                if (Call->GetTargetFunction() && Call->GetTargetFunction()->GetFName() == TEXT("BreakVector"))
                {
                    ++BreakCopies;
                }
            }
            else if (const UK2Node_VariableGet* Get = Cast<UK2Node_VariableGet>(Node))
            {
                if (Get->GetVarName() == TEXT("BoxExtent"))
                {
                    ++ExtentGetCopies;
                }
            }
        }
        TestEqual(TEXT("distant X and Y readers share one cloned BreakVector"), BreakCopies, 1);
        TestEqual(TEXT("cloned BreakVector gets one cloned BoxExtent getter"), ExtentGetCopies, 1);
        const TArray<FString> AfterFingerprint = McpGraphLayoutDiag::BuildSemanticTopologyFingerprint(FuncGraph);
        TestEqual(TEXT("semantic topology fingerprint stays identical after BreakVector localization"),
            AfterFingerprint, BeforeFingerprint);
        FKismetEditorUtilities::CompileBlueprint(BreakBP, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave);
        TestTrue(TEXT("Blueprint with localized BreakVector compiles"), BreakBP->Status != BS_Error);
    }
    // Shared getter wired to an untouched fixed reader on the left and a free reader on the right:
    // localizing the shared getter must not leave the fixed left reader wired backward from the right.
    {
        UBlueprint* FixedReaderBP = FKismetEditorUtilities::CreateBlueprint(
            AActor::StaticClass(), GetTransientPackage(), TEXT("BP_McpRuledFixedReaderGetterTest"),
            BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
        TestNotNull(TEXT("FixedReader test Blueprint created"), FixedReaderBP);
        if (!FixedReaderBP) { return false; }

        FEdGraphPinType BoolType;
        BoolType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
        FBlueprintEditorUtils::AddMemberVariable(FixedReaderBP, TEXT("UseFixedFormation"), BoolType);
        FBlueprintEditorUtils::AddMemberVariable(FixedReaderBP, TEXT("SinkA"), BoolType);
        FBlueprintEditorUtils::AddMemberVariable(FixedReaderBP, TEXT("SinkB"), BoolType);

        UEdGraph* FuncGraph = FBlueprintEditorUtils::CreateNewGraph(
            FixedReaderBP, TEXT("TestFixedReaderGetter"), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UFunction>(FixedReaderBP, FuncGraph, true, static_cast<UFunction*>(nullptr));
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : FuncGraph->Nodes)
        {
            if (UK2Node_FunctionEntry* Found = Cast<UK2Node_FunctionEntry>(Node)) { Entry = Found; break; }
        }
        if (!Entry) { return false; }
        Entry->NodePosX = 0;
        Entry->NodePosY = 0;

        UK2Node_VariableSet* FixedLeft = NewObject<UK2Node_VariableSet>(FuncGraph);
        FixedLeft->CreateNewGuid();
        FixedLeft->VariableReference.SetSelfMember(TEXT("SinkA"));
        FuncGraph->AddNode(FixedLeft, false, false);
        FixedLeft->AllocateDefaultPins();
        FixedLeft->NodePosX = 240;
        FixedLeft->NodePosY = 0;

        UK2Node_VariableSet* FixedMid = NewObject<UK2Node_VariableSet>(FuncGraph);
        FixedMid->CreateNewGuid();
        FixedMid->VariableReference.SetSelfMember(TEXT("SinkA"));
        FuncGraph->AddNode(FixedMid, false, false);
        FixedMid->AllocateDefaultPins();
        FixedMid->NodePosX = 900;
        FixedMid->NodePosY = 0;

        UK2Node_VariableSet* FreeRight = NewObject<UK2Node_VariableSet>(FuncGraph);
        FreeRight->CreateNewGuid();
        FreeRight->VariableReference.SetSelfMember(TEXT("SinkB"));
        FuncGraph->AddNode(FreeRight, false, false);
        FreeRight->AllocateDefaultPins();
        FreeRight->NodePosX = 1280;
        FreeRight->NodePosY = 0;

        UK2Node_VariableGet* SharedFlag = NewObject<UK2Node_VariableGet>(FuncGraph);
        SharedFlag->CreateNewGuid();
        SharedFlag->VariableReference.SetSelfMember(TEXT("UseFixedFormation"));
        FuncGraph->AddNode(SharedFlag, false, false);
        SharedFlag->AllocateDefaultPins();
        // Getter sits near FreeRight on the right, simulating a backward wire into FixedLeft.
        SharedFlag->NodePosX = 1040;
        SharedFlag->NodePosY = 120;

        Entry->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(FixedLeft->FindPin(UEdGraphSchema_K2::PN_Execute));
        FixedLeft->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(FixedMid->FindPin(UEdGraphSchema_K2::PN_Execute));
        FixedMid->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(FreeRight->FindPin(UEdGraphSchema_K2::PN_Execute));
        SharedFlag->FindPin(TEXT("UseFixedFormation"), EGPD_Output)->MakeLinkTo(FixedLeft->FindPin(TEXT("SinkA"), EGPD_Input));
        SharedFlag->FindPin(TEXT("UseFixedFormation"), EGPD_Output)->MakeLinkTo(FreeRight->FindPin(TEXT("SinkB"), EGPD_Input));

        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        Params.bAllowMovingExisting = false;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(FuncGraph, {FreeRight}, nullptr, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("Fixed-reader backward getter layout succeeds: %s"), *Failure), Failure.IsEmpty());
        UEdGraphPin* LeftIn = FixedLeft->FindPin(TEXT("SinkA"), EGPD_Input);
        TestTrue(TEXT("FixedLeft receives a non-backward getter copy on its left"),
            LeftIn && LeftIn->LinkedTo.Num() == 1 && LeftIn->LinkedTo[0]->GetOwningNode()->NodePosX < FixedLeft->NodePosX);
    }
    // P1-A: Whole-chain auto-knot invalidation — partial scope touching only one end of a 2-knot auto route
    // must collapse BOTH auto-knots together and reconnect directly, while leaving manual knots intact.
    {
        UEdGraph* KnotGraph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, TEXT("WholeChainAutoKnotTest"),
            UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        Blueprint->UbergraphPages.Add(KnotGraph);

        UK2Node_CallFunction* Src = NewObject<UK2Node_CallFunction>(KnotGraph);
        Src->SetFromFunction(UKismetMathLibrary::StaticClass()->FindFunctionByName(TEXT("Add_DoubleDouble")));
        Src->CreateNewGuid();
        Src->AllocateDefaultPins();
        KnotGraph->AddNode(Src, false, false);

        UK2Node_CallFunction* Dst = NewObject<UK2Node_CallFunction>(KnotGraph);
        Dst->SetFromFunction(UKismetMathLibrary::StaticClass()->FindFunctionByName(TEXT("Multiply_DoubleDouble")));
        Dst->CreateNewGuid();
        Dst->AllocateDefaultPins();
        KnotGraph->AddNode(Dst, false, false);

        UK2Node_Knot* KnotA = NewObject<UK2Node_Knot>(KnotGraph);
        KnotA->CreateNewGuid();
        KnotA->AllocateDefaultPins();
        KnotGraph->AddNode(KnotA, false, false);
        McpGraphLayoutDiag::MarkAutoLayoutKnot(KnotA);

        UK2Node_Knot* KnotB = NewObject<UK2Node_Knot>(KnotGraph);
        KnotB->CreateNewGuid();
        KnotB->AllocateDefaultPins();
        KnotGraph->AddNode(KnotB, false, false);
        McpGraphLayoutDiag::MarkAutoLayoutKnot(KnotB);

        const UEdGraphSchema* Schema = KnotGraph->GetSchema();
        UEdGraphPin* SrcOut = Src->GetReturnValuePin();
        UEdGraphPin* DstIn = Dst->FindPin(TEXT("A"), EGPD_Input);
        Schema->TryCreateConnection(SrcOut, KnotA->GetInputPin());
        Schema->TryCreateConnection(KnotA->GetOutputPin(), KnotB->GetInputPin());
        Schema->TryCreateConnection(KnotB->GetOutputPin(), DstIn);

        const TArray<FString> BeforeFp = McpGraphLayoutDiag::BuildSemanticTopologyFingerprint(KnotGraph);
        const McpGraphLayoutDiag::FGraphLayoutSnapshot Snapshot =
            McpGraphLayoutDiag::FGraphLayoutSnapshot::Capture(KnotGraph);

        // Partial scope contains only Src (1 hop from KnotA, 2 hops from KnotB).
        TSet<UEdGraphNode*> PartialScope = {Src};
        TArray<TPair<UEdGraphPin*, UEdGraphPin*>> AffectedEdges;
        const int32 Collapsed = McpGraphLayoutDiag::CollapseAutoDataKnots(KnotGraph, &PartialScope, nullptr, &AffectedEdges);
        TestEqual(TEXT("whole-chain collapse removes both auto-knots in a 2-knot chain"), Collapsed, 2);
        TestTrue(TEXT("direct link restored between Src and Dst"), SrcOut->LinkedTo.Contains(DstIn));
        TestEqual(TEXT("affected logical edge recorded"), AffectedEdges.Num(), 1);
        const TArray<FString> AfterCollapseFp = McpGraphLayoutDiag::BuildSemanticTopologyFingerprint(KnotGraph);
        TestTrue(TEXT("semantic topology unchanged after whole-chain collapse"),
            McpGraphLayoutDiag::DiffTopologyFingerprints(BeforeFp, AfterCollapseFp).IsMatched());

        // P0: Snapshot restore must bring back both removed auto-knots, exact links, and positions.
        Src->NodePosX = 999;
        Dst->NodePosY = 777;
        TestTrue(TEXT("graph snapshot restores cleanly"), Snapshot.Restore(KnotGraph));
        TestTrue(TEXT("snapshot restored KnotA"), KnotGraph->Nodes.Contains(KnotA));
        TestTrue(TEXT("snapshot restored KnotB"), KnotGraph->Nodes.Contains(KnotB));
        TestTrue(TEXT("snapshot restored Src->KnotA link"), SrcOut->LinkedTo.Contains(KnotA->GetInputPin()));
        TestTrue(TEXT("snapshot restored KnotA->KnotB link"), KnotA->GetOutputPin()->LinkedTo.Contains(KnotB->GetInputPin()));
        TestTrue(TEXT("snapshot restored KnotB->Dst link"), KnotB->GetOutputPin()->LinkedTo.Contains(DstIn));
        TestEqual(TEXT("snapshot restored Src X"), Src->NodePosX, 0);
        TestEqual(TEXT("snapshot restored Dst Y"), Dst->NodePosY, 0);

        // P2-A: Dual-metric logical edge diagnostics must detect U-turn reversals and detour length across 2 knots.
        Src->NodePosX = 0;
        Src->NodePosY = 0;
        KnotA->NodePosX = 400;
        KnotA->NodePosY = 260;
        KnotB->NodePosX = 400;
        KnotB->NodePosY = 20;
        Dst->NodePosX = 760;
        Dst->NodePosY = 0;
        const McpGraphLayoutDiag::FLayoutQualityReport LogicalReport =
            McpGraphLayoutDiag::AnalyzeGraphQuality(KnotGraph);
        TestTrue(TEXT("logical diagnostics detect U-turn data reversal"), LogicalReport.TotalDataReversalCount >= 1);
        TestTrue(TEXT("logical diagnostics flag logical long/detoured data edge"), LogicalReport.LogicalLongDataEdgeCount >= 1);
        TestTrue(TEXT("worstLogicalEdges reports 2 knots and >100px detour"),
            LogicalReport.WorstLogicalEdges.Num() >= 1 &&
            LogicalReport.WorstLogicalEdges[0].KnotCount == 2 &&
            LogicalReport.WorstLogicalEdges[0].ReversalCount >= 1 &&
            LogicalReport.WorstLogicalEdges[0].DetourLength > 100.0);
    }
    // P2-B: Whitelisted deterministic pure-math node (e.g. Multiply_DoubleDouble(Getter, 0.5)) is localized
    // for distant readers while keeping the semantic topology fingerprint invariant; Random* is never localized.
    {
        UBlueprint* MathBP = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), GetTransientPackage(),
            MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("PureMathLocalizeTest")),
            BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
        FEdGraphPinType DoublePinType;
        DoublePinType.PinCategory = UEdGraphSchema_K2::PC_Real;
        DoublePinType.PinSubCategory = UEdGraphSchema_K2::PC_Double;
        FBlueprintEditorUtils::AddMemberVariable(MathBP, TEXT("GridWidth"), DoublePinType);
        FBlueprintEditorUtils::AddMemberVariable(MathBP, TEXT("OutA"), DoublePinType);
        FBlueprintEditorUtils::AddMemberVariable(MathBP, TEXT("OutB"), DoublePinType);
        FKismetEditorUtilities::CompileBlueprint(MathBP);

        UEdGraph* MathGraph = FBlueprintEditorUtils::CreateNewGraph(
            MathBP, TEXT("TestPureMathLocalize"), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
        FBlueprintEditorUtils::AddFunctionGraph<UFunction>(MathBP, MathGraph, true, static_cast<UFunction*>(nullptr));
        UK2Node_FunctionEntry* Entry = nullptr;
        for (UEdGraphNode* Node : MathGraph->Nodes)
        {
            if (UK2Node_FunctionEntry* Found = Cast<UK2Node_FunctionEntry>(Node)) { Entry = Found; break; }
        }
        if (!Entry) { return false; }

        UK2Node_VariableGet* WidthGet = NewObject<UK2Node_VariableGet>(MathGraph);
        WidthGet->CreateNewGuid();
        WidthGet->VariableReference.SetSelfMember(TEXT("GridWidth"));
        MathGraph->AddNode(WidthGet, false, false);
        WidthGet->AllocateDefaultPins();

        UK2Node_CallFunction* HalfWidth = NewObject<UK2Node_CallFunction>(MathGraph);
        HalfWidth->SetFromFunction(UKismetMathLibrary::StaticClass()->FindFunctionByName(TEXT("Multiply_DoubleDouble")));
        HalfWidth->CreateNewGuid();
        HalfWidth->AllocateDefaultPins();
        MathGraph->AddNode(HalfWidth, false, false);
        if (UEdGraphPin* PinB = HalfWidth->FindPin(TEXT("B"), EGPD_Input))
        {
            PinB->DefaultValue = TEXT("0.5");
        }

        UK2Node_VariableSet* SetNear = NewObject<UK2Node_VariableSet>(MathGraph);
        SetNear->CreateNewGuid();
        SetNear->VariableReference.SetSelfMember(TEXT("OutA"));
        MathGraph->AddNode(SetNear, false, false);
        SetNear->AllocateDefaultPins();
        SetNear->NodePosX = 280;
        SetNear->NodePosY = 0;

        UK2Node_VariableSet* SetMid = NewObject<UK2Node_VariableSet>(MathGraph);
        SetMid->CreateNewGuid();
        SetMid->VariableReference.SetSelfMember(TEXT("OutA"));
        MathGraph->AddNode(SetMid, false, false);
        SetMid->AllocateDefaultPins();
        SetMid->NodePosX = 1100;
        SetMid->NodePosY = 0;

        UK2Node_VariableSet* SetFar = NewObject<UK2Node_VariableSet>(MathGraph);
        SetFar->CreateNewGuid();
        SetFar->VariableReference.SetSelfMember(TEXT("OutB"));
        MathGraph->AddNode(SetFar, false, false);
        SetFar->AllocateDefaultPins();
        SetFar->NodePosX = 1500;
        SetFar->NodePosY = 0;

        Entry->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(SetNear->FindPin(UEdGraphSchema_K2::PN_Execute));
        SetNear->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(SetMid->FindPin(UEdGraphSchema_K2::PN_Execute));
        SetMid->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(SetFar->FindPin(UEdGraphSchema_K2::PN_Execute));
        WidthGet->FindPin(TEXT("GridWidth"), EGPD_Output)->MakeLinkTo(HalfWidth->FindPin(TEXT("A"), EGPD_Input));
        HalfWidth->GetReturnValuePin()->MakeLinkTo(SetNear->FindPin(TEXT("OutA"), EGPD_Input));
        HalfWidth->GetReturnValuePin()->MakeLinkTo(SetFar->FindPin(TEXT("OutB"), EGPD_Input));

        const TArray<FString> BeforeFp = McpGraphLayoutDiag::BuildSemanticTopologyFingerprint(MathGraph);
        McpRuled::FParams Params;
        Params.bLocalizeSharedGetters = true;
        Params.bAllowMovingExisting = false;
        FString Failure;
        TArray<UEdGraphNode*> Added;
        McpRuled::LayoutNodes(MathGraph, {WidthGet, HalfWidth, SetFar}, nullptr, &Added, nullptr, Params, &Failure);
        TestTrue(*FString::Printf(TEXT("pure-math localization layout succeeds: %s"), *Failure), Failure.IsEmpty());
        TestTrue(TEXT("pure-math helper and its getter were localized for distant SetFar"), Added.Num() >= 2);
        const TArray<FString> AfterFp = McpGraphLayoutDiag::BuildSemanticTopologyFingerprint(MathGraph);
        TestTrue(TEXT("semantic topology fingerprint stays invariant after pure-math localization"),
            McpGraphLayoutDiag::DiffTopologyFingerprints(BeforeFp, AfterFp).IsMatched());
    }

    return true;
}
#endif
