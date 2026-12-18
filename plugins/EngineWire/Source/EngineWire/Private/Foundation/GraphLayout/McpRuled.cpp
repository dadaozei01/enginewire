#include "Foundation/GraphLayout/McpRuled.h"
#include "Foundation/GraphLayout/McpWireGeometry.h"

namespace McpRuled
{
namespace RuledSteps
{
bool IsExecShape(const FShape& Shape)
{
    return Shape.ExecIn >= 0.0f || Shape.ExecOut.Num() > 0;
}

// Where a node's white line runs, from its top: its exec input, else its first exec output (an event).
float ExecLine(const FShape& Shape)
{
    return Shape.ExecIn >= 0.0f ? Shape.ExecIn : (Shape.ExecOut.Num() > 0 ? Shape.ExecOut[0] : Shape.Height * 0.5f);
}

// Nodes at positions relative to a local origin, moved as one when placed.
struct FPart
{
    TArray<int32> Nodes;
    TArray<FVector2D> At;

    void Add(int32 Node, const FVector2D& Where)
    {
        Nodes.Add(Node);
        At.Add(Where);
    }
    void Append(const FPart& Other, const FVector2D& Offset)
    {
        for (int32 Index = 0; Index < Other.Nodes.Num(); ++Index)
        {
            Add(Other.Nodes[Index], Other.At[Index] + Offset);
        }
    }
};

class FSolver
{
public:
    FSolver(const FProblem& InProblem, const FParams& InParams) : P(InProblem), K(InParams), Count(InProblem.Shapes.Num())
    {
        In.SetNum(Count);
        Out.SetNum(Count);
        for (int32 Link = 0; Link < P.Links.Num(); ++Link)
        {
            const FLink& Each = P.Links[Link];
            if (P.Shapes.IsValidIndex(Each.From) && P.Shapes.IsValidIndex(Each.To) && Each.From != Each.To)
            {
                Out[Each.From].Add(Link);
                In[Each.To].Add(Link);
            }
        }
        for (TArray<int32>& List : Out)
        {
            List.StableSort([this](int32 A, int32 B) { return P.Links[A].FromPin < P.Links[B].FromPin; });
        }
        for (TArray<int32>& List : In)
        {
            List.StableSort([this](int32 A, int32 B) { return P.Links[A].ToPin < P.Links[B].ToPin; });
        }
        Pos = P.Pos;
        Pos.SetNum(Count);
        Done.Init(false, Count);
        for (int32 Node = 0; Node < Count; ++Node)
        {
            Done[Node] = !IsFree(Node);
        }
        // Regions: partition strictly by exec ownership first so shared pure variables or delegate
        // bindings never merge unrelated events into one giant region (EW-002 / EW-005).
        Region.SetNum(Count);
        for (int32 Node = 0; Node < Count; ++Node)
        {
            Region[Node] = Node;
        }
        const auto Root = [this](int32 Node)
        {
            while (Region[Node] != Node)
            {
                Node = Region[Node] = Region[Region[Node]];
            }
            return Node;
        };
        bool bAnyExecNode = false;
        for (int32 Node = 0; Node < Count; ++Node)
        {
            bAnyExecNode |= IsExecShape(P.Shapes[Node]);
        }
        for (const FLink& Each : P.Links)
        {
            if (Each.bExec && Region.IsValidIndex(Each.From) && Region.IsValidIndex(Each.To))
            {
                Region[Root(Each.From)] = Root(Each.To);
            }
        }
        for (int32 Node = 0; Node < Count; ++Node)
        {
            Region[Node] = Root(Node);
        }
        if (bAnyExecNode)
        {
            // Assign pure data nodes to the first exec consumer region that reaches them via data links
            // without merging distinct exec regions that happen to share a pure producer.
            TArray<bool> ClaimedByExec;
            ClaimedByExec.Init(false, Count);
            TArray<int32> PureQueue;
            for (int32 Node = 0; Node < Count; ++Node)
            {
                if (IsExecShape(P.Shapes[Node]))
                {
                    ClaimedByExec[Node] = true;
                    PureQueue.Add(Node);
                }
            }
            for (int32 Head = 0; Head < PureQueue.Num(); ++Head)
            {
                const int32 Consumer = PureQueue[Head];
                for (const int32 Link : In[Consumer])
                {
                    const FLink& Each = P.Links[Link];
                    if (Each.bExec || Each.bDelegate || ClaimedByExec[Each.From] || IsExecShape(P.Shapes[Each.From]))
                    {
                        continue;
                    }
                    ClaimedByExec[Each.From] = true;
                    Region[Each.From] = Region[Consumer];
                    PureQueue.Add(Each.From);
                }
            }
            // Group remaining unconsumed (dead) pure nodes among themselves.
            for (const FLink& Each : P.Links)
            {
                if (!Each.bExec && !Each.bDelegate && Region.IsValidIndex(Each.From) && Region.IsValidIndex(Each.To) &&
                    !ClaimedByExec[Each.From] && !ClaimedByExec[Each.To])
                {
                    Region[Root(Each.From)] = Root(Each.To);
                }
            }
            for (int32 Node = 0; Node < Count; ++Node)
            {
                if (!ClaimedByExec[Node])
                {
                    Region[Node] = Root(Node);
                }
            }
        }
        else
        {
            // Pure-only graph: union non-delegate data links as before.
            for (const FLink& Each : P.Links)
            {
                if (!Each.bDelegate && Region.IsValidIndex(Each.From) && Region.IsValidIndex(Each.To))
                {
                    Region[Root(Each.From)] = Root(Each.To);
                }
            }
            for (int32 Node = 0; Node < Count; ++Node)
            {
                Region[Node] = Root(Node);
            }
        }
        ObstacleAt = P.Obstacles;
        SharedPure.Init(false, Count);
        TransitiveExecProducers.SetNum(Count);
        if (bAnyExecNode)
        {
            TArray<int32> PureOrder;
            TSet<int32> PureSeen;
            TFunction<void(int32)> VisitPure = [&](int32 Node)
            {
                if (PureSeen.Contains(Node) || IsExecShape(P.Shapes[Node])) { return; }
                PureSeen.Add(Node);
                for (const int32 Link : In[Node])
                {
                    const FLink& Each = P.Links[Link];
                    if (!Each.bExec && !Each.bDelegate)
                    {
                        if (IsExecShape(P.Shapes[Each.From]))
                        {
                            TransitiveExecProducers[Node].AddUnique(Each.From);
                        }
                        else
                        {
                            VisitPure(Each.From);
                            for (const int32 ExecP : TransitiveExecProducers[Each.From])
                            {
                                TransitiveExecProducers[Node].AddUnique(ExecP);
                            }
                        }
                    }
                }
            };
            for (int32 Node = 0; Node < Count; ++Node)
            {
                if (!IsExecShape(P.Shapes[Node])) { VisitPure(Node); }
            }
        }
        if (K.bDeferSharedPureNodes && bAnyExecNode)
        {
            TArray<int32> PrimaryExecOwner;
            PrimaryExecOwner.Init(INDEX_NONE, Count);
            for (int32 ExecNode = 0; ExecNode < Count; ++ExecNode)
            {
                if (!IsExecShape(P.Shapes[ExecNode]))
                {
                    continue;
                }
                TSet<int32> VisitedFromExec;
                TArray<int32> Stack = {ExecNode};
                while (Stack.Num() > 0)
                {
                    const int32 Consumer = Stack.Pop(EAllowShrinking::No);
                    for (const int32 Link : In[Consumer])
                    {
                        const FLink& Each = P.Links[Link];
                        if (Each.bExec || Each.bDelegate || IsExecShape(P.Shapes[Each.From]))
                        {
                            continue;
                        }
                        if (VisitedFromExec.Contains(Each.From))
                        {
                            continue;
                        }
                        VisitedFromExec.Add(Each.From);
                        if (PrimaryExecOwner[Each.From] == INDEX_NONE)
                        {
                            PrimaryExecOwner[Each.From] = ExecNode;
                            Stack.Add(Each.From);
                        }
                        else if (PrimaryExecOwner[Each.From] != ExecNode)
                        {
                            // Shared by multiple distinct exec consumers: defer to centroid/left-bus pass.
                            SharedPure[Each.From] = true;
                        }
                    }
                }
            }
        }
        RebuildPlaced();
    }

    FSolution Run()
    {
        // Rows that go on from a node that stays, in link order; then rows from nodes nothing runs (events).
        for (int32 Link = 0; Link < P.Links.Num(); ++Link)
        {
            const FLink& Each = P.Links[Link];
            if (Each.bExec && In[Each.To].Contains(Link) && !IsFree(Each.From) && IsFree(Each.To) && IsExecShape(P.Shapes[Each.To]))
            {
                Queue.Add({Each.To, Link, false});
            }
        }
        TArray<FStart> DelegateRoots;
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (IsFree(Node) && IsExecShape(P.Shapes[Node]) &&
                !In[Node].ContainsByPredicate([this](int32 Link) { return P.Links[Link].bExec; }))
            {
                const bool bIsDelegateCallback =
                    Out[Node].ContainsByPredicate([this](int32 Link) { return P.Links[Link].bDelegate; }) ||
                    In[Node].ContainsByPredicate([this](int32 Link) { return P.Links[Link].bDelegate; });
                if (bIsDelegateCallback)
                {
                    DelegateRoots.Add({Node, INDEX_NONE, false});
                }
                else
                {
                    Queue.Add({Node, INDEX_NONE, false});
                }
            }
        }
        // Schedule delegate callback events after regular roots/continuations so their BindEvent partner
        // is already placed and can provide a local spatial anchor (EW-005).
        Queue.Append(DelegateRoots);
        NextRootY = P.Origin.Y;
        Drain();
        // An exec node reached only round a loop of free nodes: the loop starts at it.
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (!Done[Node] && IsExecShape(P.Shapes[Node]))
            {
                Queue.Add({Node, INDEX_NONE, false});
                Drain();
            }
        }
        // Place pure nodes shared across multiple exec consumers at their consumers' left-bus / median Y.
        if (K.bDeferSharedPureNodes)
        {
            PlaceSharedPureNodes();
        }
        // Data read by a node that stays (or is placed): laid out as that node's input group, beside it.
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (!Done[Node])
            {
                continue;
            }
            // Locked readers must use PlaceValue's local obstacle search below.
            // Placing the entire feed at the reader first can push it past every event.
            if (!K.bAllowMovingExisting && !IsFree(Node)) { continue; }
            FPart Inputs;
            Feeds(Node, FVector2D::ZeroVector, Inputs);
            if (Inputs.Nodes.Num() > 0)
            {
                PlaceBlock(Inputs, Pos[Node], false, static_cast<float>(Pos[Node].Y));
            }
        }
        // Pure nodes no free node reads: beside the placed node that reads them, else at the origin.
        for (int32 Node = 0; Node < Count; ++Node)
        {
            const bool bTop = !Out[Node].ContainsByPredicate([this](int32 Link) { return IsFree(P.Links[Link].To) && !Done[P.Links[Link].To]; });
            if (!Done[Node] && bTop)
            {
                PlaceValue(Node);
            }
        }
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (!Done[Node])
            {
                PlaceValue(Node);
            }
        }
        // Route terminal completion down a short corridor beside its source, then along the bottom lane.
        // Do this after floating regions settle so every point uses the final graph positions.
        TArray<int32> Terminals = TerminalRows.Array();
        Terminals.Sort();
        for (const int32 Terminal : Terminals)
        {
            // An early-exit result may have been encountered before a loop's lower body row. Revisit it
            // now, after every branch and value is placed, rather than routing across later rows.
            FPart Result;
            Result.Add(Terminal, FVector2D::ZeroVector);
            // Carry private data inputs (not a shared source or a fixed node) with their return.
            for (int32 Reader = 0; Reader < Result.Nodes.Num(); ++Reader)
            {
                for (const int32 Link : In[Result.Nodes[Reader]])
                {
                    const FLink& Wire = P.Links[Link];
                    if (Wire.bExec || !IsFree(Wire.From) || IsExecShape(P.Shapes[Wire.From]) || Result.Nodes.Contains(Wire.From)) { continue; }
                    const bool bPrivate = !Out[Wire.From].ContainsByPredicate([&](int32 Output) { return !Result.Nodes.Contains(P.Links[Output].To); });
                    if (bPrivate) { Result.Add(Wire.From, Pos[Wire.From] - Pos[Terminal]); }
                }
            }
            const bool bPushToFarCorner = ShouldDeferTerminalToFarCorner(Terminal);
            if (bPushToFarCorner)
            {
                FVector2D Want = Pos[Terminal];
                for (int32 Other = 0; Other < Count; ++Other)
                {
                    if (!Result.Nodes.Contains(Other) && Region[Other] == Region[Terminal] && !TerminalRows.Contains(Other))
                    {
                        Want.X = FMath::Max(Want.X, Pos[Other].X + P.Shapes[Other].Width + K.ExecGap);
                        Want.Y = FMath::Max(Want.Y, Pos[Other].Y + P.Shapes[Other].Height + K.RowGap);
                    }
                }
                if (!Want.Equals(Pos[Terminal], 0.5))
                {
                    float TerminalPushLine = NoLine;
                    for (const int32 Link : In[Terminal])
                    {
                        const FLink& Wire = P.Links[Link];
                        if (Wire.bExec)
                        {
                            const float SourceLine = static_cast<float>(Pos[Wire.From].Y + ExecLine(P.Shapes[Wire.From]));
                            TerminalPushLine = TerminalPushLine <= NoLine ? SourceLine : FMath::Min(TerminalPushLine, SourceLine);
                        }
                    }
                    for (const int32 ResultNode : Result.Nodes)
                    {
                        Done[ResultNode] = false;
                        Settled.Remove(ResultNode);
                    }
                    RebuildPlaced();
                    PlaceBlock(Result, Want, false, TerminalPushLine, TerminalPushLine > NoLine);
                }
            }
            TMap<int32, FVector2D> SourceExits;
            for (const int32 Link : In[Terminal])
            {
                const FLink& Wire = P.Links[Link];
                if (!Wire.bExec) { continue; }
                const FShape& Source = P.Shapes[Wire.From];
                const float Output = Source.ExecOut.IsValidIndex(Wire.FromPin) ? Source.ExecOut[Wire.FromPin] : ExecLine(Source);
                const FVector2D FromPt(Pos[Wire.From].X + Source.Width, Pos[Wire.From].Y + Output);
                const FVector2D ToPt(Pos[Terminal].X, Pos[Terminal].Y + P.Shapes[Terminal].ExecIn);
                // Prefer a 0-knot direct link for non-deferred single-entry returns whenever unobstructed.
                // Multi-entry shared convergence / loop-completion terminals keep a consistent shared corridor.
                bool bDirectClear = !bPushToFarCorner && ToPt.X >= FromPt.X + 16.0;
                if (bDirectClear)
                {
                    const McpWireGeometry::FWire DirectWire(FromPt, ToPt);
                    for (int32 Other = 0; Other < Count; ++Other)
                    {
                        if (Other == Wire.From || Other == Terminal || !IsPlaced(Other)) { continue; }
                        if (DirectWire.Crosses(BoxAt(Other, Pos[Other]).ExpandBy(4.0)))
                        {
                            bDirectClear = false;
                            break;
                        }
                    }
                    if (bDirectClear)
                    {
                        for (const FBox2D& Obs : ObstacleAt)
                        {
                            if (Obs.bIsValid && DirectWire.Crosses(Obs))
                            {
                                bDirectClear = false;
                                break;
                            }
                        }
                    }
                }
                if (bDirectClear)
                {
                    continue;
                }
                const float X = Pos[Wire.From].X + Source.Width + K.DataGap * 0.5f;
                FRowBreak Route;
                Route.Link = Link;
                const FVector2D* ExistingExit = SourceExits.Find(Wire.From);
                const FVector2D ExitA = ExistingExit ? *ExistingExit : FVector2D(X, Pos[Wire.From].Y + Output);
                SourceExits.Add(Wire.From, ExitA);
                const double TargetY = Pos[Terminal].Y + P.Shapes[Terminal].ExecIn;
                // Never emit a vertical same-X double-knot pair (A.X == B.X, |A.Y - B.Y| > 0), which
                // forces UE's horizontal Bezier tangents into an ugly reverse-S / Z kink.
                const double MaxSafeBX = ToPt.X - FMath::Max(32.0, static_cast<double>(K.DataGap) * 0.5);
                if (FMath::Abs(TargetY - ExitA.Y) > 1.0 && MaxSafeBX >= ExitA.X + 48.0)
                {
                    const double Stagger = FMath::Clamp(FMath::Abs(TargetY - ExitA.Y) * 0.25, 48.0, MaxSafeBX - ExitA.X);
                    Route.A = ExitA;
                    Route.B = FVector2D(ExitA.X + Stagger, TargetY);
                }
                else
                {
                    Route.bSingleKnot = true;
                    Route.A = FVector2D(FMath::Min(static_cast<double>(X), FMath::Max(FromPt.X + 24.0, ToPt.X - 32.0)), TargetY);
                    Route.B = Route.A;
                }
                Breaks.Add(Route);
            }
        }
        if (K.bRouteBackwardExecs)
        {
            RouteBackwardExecEdges();
        }
        bool bHasReevalDataLinks = false;
        if (!K.bRouteLongDataEdges)
        {
            for (const FLink& Each : P.Links)
            {
                if (!Each.bExec && !Each.bDelegate && Each.bWasAutoRouted)
                {
                    bHasReevalDataLinks = true;
                    break;
                }
            }
        }
        if (K.bRouteLongDataEdges || bHasReevalDataLinks)
        {
            ClearDirectInputs();
            RouteLongDataEdges();
        }
        return FSolution{Pos, Breaks};
    }

private:
    struct FStart
    {
        int32 Node = INDEX_NONE;
        // The exec wire into Node from the node it goes on from; none for a root.
        int32 Link = INDEX_NONE;
        // A row break: Node starts the next row of the row Link leaves.
        bool bBreak = false;
        // A second exec output's row: it belongs below the row it leaves, so it never slides along it.
        bool bSide = false;
    };

    const FProblem& P;
    const FParams& K;
    const int32 Count;
    TArray<TArray<int32>> In;
    TArray<TArray<int32>> Out;
    TArray<FVector2D> Pos;
    TArray<bool> Done;
    TArray<bool> SharedPure;
    TArray<TArray<int32>> TransitiveExecProducers;
    TArray<int32> Region;
    TArray<FBox2D> PlacedBox;
    TArray<int32> PlacedRegion;
    TMap<int32, FBox2D> RegionBox;
    TArray<FBox2D> ObstacleAt;
    TArray<FStart> Queue;
    TArray<FStart> DeferredMerges;
    TSet<int32> DeferredMergeNodes;
    // Free nodes placed so far.
    TSet<int32> Settled;
    // A new event's region while its rows are laid out among themselves; then it moves as one clear of the others.
    int32 Floating = INDEX_NONE;
    TArray<int32> FloatingNodes;
    int32 FloatingBreaks = 0;
    TArray<FRowBreak> Breaks;
    TSet<int32> TerminalRows;
    // For a break: the row it leaves, so the reroutes go between that row and the next.
    TMap<int32, TArray<int32>> RowOfBreak;
    TMap<int32, float> RowLeftOfBreak;
    float NextRootY = 0.0f;
    // No line to keep: PlaceBlock only moves the block itself.
    static constexpr float NoLine = -1.0e30f;

    bool IsFree(int32 Node) const
    {
        return P.Free.IsValidIndex(Node) && P.Free[Node];
    }

    // Returns true only for shared multi-entry convergence returns (ExecInCount >= 2) or true
    // loop-completion terminals (where the primary exec arm has >= 2 chained body nodes not ending
    // at a ReturnNode). Single-entry early-exit ReturnNodes stay close to their owning Branch/IsValid.
    bool ShouldDeferTerminalToFarCorner(int32 Terminal) const
    {
        int32 ExecInCount = 0;
        for (const int32 Link : In[Terminal])
        {
            const FLink& Wire = P.Links[Link];
            if (!Wire.bExec) { continue; }
            ++ExecInCount;
            if (ExecInCount >= 2)
            {
                return true;
            }
            if (Wire.FromPin > 0)
            {
                for (const int32 SibLink : Out[Wire.From])
                {
                    const FLink& Sib = P.Links[SibLink];
                    if (Sib.bExec && Sib.FromPin == 0 && Sib.To != Terminal)
                    {
                        bool bBodyContinues = false;
                        for (const int32 NextLink : Out[Sib.To])
                        {
                            if (P.Links[NextLink].bExec)
                            {
                                bBodyContinues = true;
                                break;
                            }
                        }
                        if (bBodyContinues)
                        {
                            int32 Cur = Sib.To;
                            int32 Steps = 0;
                            while (Steps < 64)
                            {
                                int32 NextExec = INDEX_NONE;
                                for (const int32 OutL : Out[Cur])
                                {
                                    if (P.Links[OutL].bExec && P.Links[OutL].FromPin == 0)
                                    {
                                        NextExec = P.Links[OutL].To;
                                        break;
                                    }
                                }
                                if (NextExec == INDEX_NONE)
                                {
                                    if (P.Shapes[Cur].ExecOut.Num() > 0)
                                    {
                                        return true;
                                    }
                                    break;
                                }
                                Cur = NextExec;
                                ++Steps;
                            }
                        }
                    }
                }
            }
        }
        return false;
    }
    float Width(int32 Node) const
    {
        return P.Shapes[Node].Width;
    }
    FBox2D BoxAt(int32 Node, const FVector2D& TopLeft) const
    {
        return FBox2D(TopLeft, TopLeft + FVector2D(P.Shapes[Node].Width, P.Shapes[Node].Height));
    }
    static FBox2D Bounds(const FProblem& Problem, const FPart& Part)
    {
        FBox2D Box(ForceInit);
        for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
        {
            const FShape& Shape = Problem.Shapes[Part.Nodes[Index]];
            Box += Part.At[Index];
            Box += Part.At[Index] + FVector2D(Shape.Width, Shape.Height);
        }
        return Box;
    }

    // Computes left-to-right DAG column X coordinates for every unclaimed free pure node feeding Root (at RootX)
    // so a shared pure producer read at multiple depths always sits to the left of its deepest reader.
    void ComputeDataX(int32 Root, float RootX, TMap<int32, float>& OutX) const
    {
        TArray<int32> Reachable;
        TSet<int32> Seen;
        TArray<int32> Open = {Root};
        while (Open.Num() > 0)
        {
            const int32 Consumer = Open.Pop(EAllowShrinking::No);
            const FShape& Reader = P.Shapes[Consumer];
            for (const int32 Link : In[Consumer])
            {
                const FLink& Each = P.Links[Link];
                if (Each.bExec || Done[Each.From] || SharedPure[Each.From] || IsExecShape(P.Shapes[Each.From]) ||
                    !P.Shapes[Each.From].DataOut.IsValidIndex(Each.FromPin) || !Reader.DataIn.IsValidIndex(Each.ToPin))
                {
                    continue;
                }
                if (!Seen.Contains(Each.From))
                {
                    Seen.Add(Each.From);
                    Reachable.Add(Each.From);
                    Open.Add(Each.From);
                }
            }
        }
        if (Reachable.Num() == 0)
        {
            return;
        }
        for (const int32 Node : Reachable)
        {
            OutX.Add(Node, TNumericLimits<float>::Max());
        }
        const FShape& RootShape = P.Shapes[Root];
        for (const int32 Link : In[Root])
        {
            const FLink& Each = P.Links[Link];
            if (!Each.bExec && Seen.Contains(Each.From) && P.Shapes[Each.From].DataOut.IsValidIndex(Each.FromPin) &&
                RootShape.DataIn.IsValidIndex(Each.ToPin))
            {
                float& X = OutX[Each.From];
                X = FMath::Min(X, RootX - K.DataGap - Width(Each.From));
            }
        }
        for (int32 Pass = 0; Pass < Reachable.Num(); ++Pass)
        {
            bool bChanged = false;
            for (const int32 Consumer : Reachable)
            {
                const float ConsumerX = OutX[Consumer];
                if (ConsumerX >= TNumericLimits<float>::Max() * 0.5f)
                {
                    continue;
                }
                const FShape& Reader = P.Shapes[Consumer];
                for (const int32 Link : In[Consumer])
                {
                    const FLink& Each = P.Links[Link];
                    if (!Each.bExec && Seen.Contains(Each.From) && P.Shapes[Each.From].DataOut.IsValidIndex(Each.FromPin) &&
                        Reader.DataIn.IsValidIndex(Each.ToPin))
                    {
                        const float WantX = ConsumerX - K.DataGap - Width(Each.From);
                        if (WantX < OutX[Each.From] - 0.5f)
                        {
                            OutX[Each.From] = WantX;
                            bChanged = true;
                        }
                    }
                }
            }
            if (!bChanged)
            {
                break;
            }
        }
    }

    // Recursive worker for Feeds: places unclaimed pure inputs using precomputed DAG X positions (FixedX).
    // Single-column leaves keep uniform centered pitch; multi-node subtrees pack using exact 2D box clearance so
    // distant X columns do not force giant vertical gaps.
    void FeedsWithX(int32 Consumer, float AtY, const TMap<int32, float>& FixedX, FPart& Part)
    {
        struct FChild
        {
            FPart Tree;
            FBox2D Box;
            float Anchor = 0.0f;
            float Target = 0.0f;
        };
        TArray<FChild> Kids;
        const FShape& Reader = P.Shapes[Consumer];
        float ReservedUpperSharedPinY = -TNumericLimits<float>::Max();
        for (const int32 Link : In[Consumer])
        {
            const FLink& Each = P.Links[Link];
            if (Each.bExec || !P.Shapes[Each.From].DataOut.IsValidIndex(Each.FromPin) || !Reader.DataIn.IsValidIndex(Each.ToPin))
            {
                continue;
            }
            if (SharedPure[Each.From] && !Done[Each.From])
            {
                ReservedUpperSharedPinY = FMath::Max(ReservedUpperSharedPinY, Reader.DataIn[Each.ToPin]);
                continue;
            }
            if (Done[Each.From] || SharedPure[Each.From] || IsExecShape(P.Shapes[Each.From]))
            {
                continue;
            }
            const float* NodeX = FixedX.Find(Each.From);
            if (!NodeX)
            {
                continue;
            }
            Done[Each.From] = true;
            FChild& Kid = Kids.AddDefaulted_GetRef();
            Kid.Tree.Add(Each.From, FVector2D(*NodeX, 0.0));
            FeedsWithX(Each.From, 0.0f, FixedX, Kid.Tree);
            Kid.Box = Bounds(P, Kid.Tree);
            Kid.Anchor = P.Shapes[Each.From].DataOut[Each.FromPin];
            Kid.Target = Reader.DataIn[Each.ToPin];
        }
        if (Kids.Num() == 0)
        {
            return;
        }
        // If a deferred shared pure feeds an input pin above Kids[0], keep Kids[0]'s top clear of that upper
        // pin's horizontal corridor so the shared wire passes straight into the upper pin without crossing Kids[0].
        const bool bReserveUpper = (ReservedUpperSharedPinY > -1.0e20f && ReservedUpperSharedPinY < Kids[0].Target);
        const float MinKidsTopY = bReserveUpper ? (ReservedUpperSharedPinY + K.InputGap) : -TNumericLimits<float>::Max();
        if (Kids.Num() == 1)
        {
            float OffsetY = Kids[0].Target - Kids[0].Anchor;
            if (bReserveUpper)
            {
                OffsetY = FMath::Max(OffsetY, MinKidsTopY - static_cast<float>(Kids[0].Box.Min.Y));
            }
            Part.Append(Kids[0].Tree, FVector2D(0.0, AtY + OffsetY));
            return;
        }
        bool bAllLeaves = true;
        for (const FChild& Kid : Kids)
        {
            bAllLeaves &= (Kid.Tree.Nodes.Num() == 1);
        }
        if (bAllLeaves)
        {
            // Output pins an even pitch apart, the least that keeps the subtrees InputGap apart, centred on the input pins.
            float Pitch = 0.0f;
            for (int32 Index = 0; Index + 1 < Kids.Num(); ++Index)
            {
                const FChild& Upper = Kids[Index];
                const FChild& Lower = Kids[Index + 1];
                Pitch = FMath::Max(Pitch, (Upper.Box.Max.Y - Upper.Anchor) + K.InputGap + (Lower.Anchor - Lower.Box.Min.Y));
            }
            float First = (Kids[0].Target + Kids.Last().Target) * 0.5f - (Kids.Num() - 1) * Pitch * 0.5f;
            if (bReserveUpper)
            {
                const float Kid0Top = First - Kids[0].Anchor + static_cast<float>(Kids[0].Box.Min.Y);
                if (Kid0Top < MinKidsTopY)
                {
                    First += (MinKidsTopY - Kid0Top);
                }
            }
            for (int32 Index = 0; Index < Kids.Num(); ++Index)
            {
                const FChild& Kid = Kids[Index];
                const float Line = First + Index * Pitch;
                Part.Append(Kid.Tree, FVector2D(0.0, AtY + Line - Kid.Anchor));
            }
            return;
        }
        // Multi-node subtrees: pack each sibling against earlier siblings using actual 2D X-overlap clearance while
        // preserving top-to-bottom pin order.
        TArray<float> RelY;
        RelY.SetNum(Kids.Num());
        TArray<FBox2D> Placed;
        RelY[0] = 0.0f;
        for (int32 NodeAt = 0; NodeAt < Kids[0].Tree.Nodes.Num(); ++NodeAt)
        {
            const FVector2D Pos0(Kids[0].Tree.At[NodeAt].X, Kids[0].Tree.At[NodeAt].Y - Kids[0].Anchor);
            Placed.Add(BoxAt(Kids[0].Tree.Nodes[NodeAt], Pos0));
        }
        bool bHasBypassWire = false;
        for (int32 Index = 1; Index < Kids.Num(); ++Index)
        {
            const FChild& Kid = Kids[Index];
            float Line = RelY[Index - 1] + FMath::Max(0.0f, Kid.Target - Kids[Index - 1].Target);
            for (int32 NodeAt = 0; NodeAt < Kid.Tree.Nodes.Num(); ++NodeAt)
            {
                const int32 KidNode = Kid.Tree.Nodes[NodeAt];
                const float MinX = static_cast<float>(Kid.Tree.At[NodeAt].X);
                const float MaxX = MinX + P.Shapes[KidNode].Width;
                const float LocalMinY = static_cast<float>(Kid.Tree.At[NodeAt].Y);
                for (const FBox2D& Earlier : Placed)
                {
                    if (Earlier.Min.X - K.NodePad < MaxX && MinX - K.NodePad < Earlier.Max.X)
                    {
                        Line = FMath::Max(Line, static_cast<float>(Earlier.Max.Y + K.InputGap + Kid.Anchor - LocalMinY));
                    }
                }
                // Earlier sibling roots placed further left (e.g. BasePos in col -2 feeding MakeArray[0])
                // send a horizontal wire from EarlierRoot.MaxX to Consumer (X = 0) at Y = RelY[E].
                // Keep any intermediate node sitting between EarlierRoot.MaxX and 0 below that wire corridor.
                for (int32 E = 0; E < Index; ++E)
                {
                    if (Kids[E].Tree.Nodes.Num() > 0)
                    {
                        const int32 EarlierRoot = Kids[E].Tree.Nodes[0];
                        const float EarlierRootMaxX = static_cast<float>(Kids[E].Tree.At[0].X) + P.Shapes[EarlierRoot].Width;
                        if (MaxX > EarlierRootMaxX - K.NodePad && MinX < K.NodePad)
                        {
                            constexpr float WireClear = 6.0f;
                            Line = FMath::Max(Line, RelY[E] + WireClear + Kid.Anchor - LocalMinY);
                            bHasBypassWire = true;
                        }
                    }
                }
            }
            RelY[Index] = Line;
            for (int32 NodeAt = 0; NodeAt < Kid.Tree.Nodes.Num(); ++NodeAt)
            {
                const FVector2D PosK(Kid.Tree.At[NodeAt].X, Line - Kid.Anchor + Kid.Tree.At[NodeAt].Y);
                Placed.Add(BoxAt(Kid.Tree.Nodes[NodeAt], PosK));
            }
        }
        // Principle 1 (Top-Pin Anchoring): when an earlier far-left sibling sends a straight bypass wire into
        // the top pin (e.g. BasePos -> MakeArray[0]), anchor Kids[0] directly at Kids[0].Target instead of
        // lifting the whole stack up to center it — maximizing straight horizontal wires.
        float Shift = bHasBypassWire
            ? (Kids[0].Target - RelY[0])
            : ((Kids[0].Target + Kids.Last().Target) * 0.5f - (RelY[0] + RelY.Last()) * 0.5f);
        if (bReserveUpper)
        {
            const float Kid0Top = Shift + RelY[0] - Kids[0].Anchor + static_cast<float>(Kids[0].Box.Min.Y);
            if (Kid0Top < MinKidsTopY)
            {
                Shift += (MinKidsTopY - Kid0Top);
            }
        }
        const int32 PartStart = Part.Nodes.Num();
        for (int32 Index = 0; Index < Kids.Num(); ++Index)
        {
            Part.Append(Kids[Index].Tree, FVector2D(0.0, AtY + Shift + RelY[Index] - Kids[Index].Anchor));
        }
        // Principle 2 (Upper-to-Top / Lower-to-Bottom Symmetry): if a pure leaf inside this subtree feeds
        // >= 2 sibling nodes in Part exclusively through lower input pins (ToPin > 0, e.g. PatrolOffset -> +.B and -.B),
        // align it with the bottom-most consumer pin when collision-free, forming a clean symmetric weave with
        // an extra straight horizontal wire at the bottom.
        for (int32 Pi = PartStart; Pi < Part.Nodes.Num(); ++Pi)
        {
            const int32 Leaf = Part.Nodes[Pi];
            if (In[Leaf].Num() > 0)
            {
                continue;
            }
            int32 PartConsumers = 0;
            bool bAllLowerPins = true;
            double MaxTargetY = -TNumericLimits<double>::Max();
            for (const int32 OutLink : Out[Leaf])
            {
                const FLink& E = P.Links[OutLink];
                if (E.bExec || E.bDelegate || !P.Shapes[Leaf].DataOut.IsValidIndex(E.FromPin) ||
                    !P.Shapes[E.To].DataIn.IsValidIndex(E.ToPin))
                {
                    continue;
                }
                if (E.ToPin == 0)
                {
                    bAllLowerPins = false;
                    break;
                }
                const int32 ToIdx = Part.Nodes.Find(E.To);
                if (ToIdx != INDEX_NONE)
                {
                    ++PartConsumers;
                    const double TargetY = Part.At[ToIdx].Y + P.Shapes[E.To].DataIn[E.ToPin] - P.Shapes[Leaf].DataOut[E.FromPin];
                    MaxTargetY = FMath::Max(MaxTargetY, TargetY);
                }
            }
            if (bAllLowerPins && PartConsumers >= 2 && MaxTargetY > Part.At[Pi].Y + 4.0)
            {
                const FVector2D CandAt(Part.At[Pi].X, MaxTargetY);
                const FBox2D CandBox = BoxAt(Leaf, CandAt);
                bool bBlocked = false;
                for (int32 OtherIdx = PartStart; OtherIdx < Part.Nodes.Num(); ++OtherIdx)
                {
                    if (OtherIdx == Pi)
                    {
                        continue;
                    }
                    const FBox2D OtherBox = BoxAt(Part.Nodes[OtherIdx], Part.At[OtherIdx]);
                    if (CandBox.Min.X - K.NodePad < OtherBox.Max.X && OtherBox.Min.X - K.NodePad < CandBox.Max.X &&
                        CandBox.Min.Y - K.InputGap < OtherBox.Max.Y && OtherBox.Min.Y - K.InputGap < CandBox.Max.Y)
                    {
                        bBlocked = true;
                        break;
                    }
                }
                if (!bBlocked)
                {
                    Part.At[Pi].Y = MaxTargetY;
                }
            }
        }
    }

    // Lays out the producers of Consumer's data inputs that are still to place (claiming them), Consumer at At.
    void Feeds(int32 Consumer, const FVector2D& At, FPart& Part)
    {
        TMap<int32, float> FixedX;
        ComputeDataX(Consumer, static_cast<float>(At.X), FixedX);
        if (FixedX.Num() > 0)
        {
            FeedsWithX(Consumer, static_cast<float>(At.Y), FixedX, Part);
        }
    }

    static bool Cross(const FBox2D& A, const FBox2D& B)
    {
        return A.Min.X < B.Max.X && B.Min.X < A.Max.X && A.Min.Y < B.Max.Y && B.Min.Y < A.Max.Y;
    }

    int32 ObstacleRegion(int32 Index) const
    {
        const int32 Owner = P.ObstacleOwner.IsValidIndex(Index) ? P.ObstacleOwner[Index] : INDEX_NONE;
        return Region.IsValidIndex(Owner) ? Region[Owner] : -2 - Index;
    }

    void AddPlaced(const FBox2D& Box, int32 InRegion)
    {
        PlacedBox.Add(Box);
        PlacedRegion.Add(InRegion);
        if (FBox2D* Existing = RegionBox.Find(InRegion))
        {
            *Existing += Box;
        }
        else
        {
            RegionBox.Add(InRegion, Box);
        }
    }

    // Every placed box again, from Pos (after room was made) and the obstacles.
    void RebuildPlaced()
    {
        PlacedBox.Reset();
        PlacedRegion.Reset();
        RegionBox.Reset();
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (Done[Node] && (!IsFree(Node) || Settled.Contains(Node)))
            {
                AddPlaced(BoxAt(Node, Pos[Node]), Region[Node]);
            }
        }
        for (int32 Index = 0; Index < ObstacleAt.Num(); ++Index)
        {
            AddPlaced(ObstacleAt[Index], ObstacleRegion(Index));
        }
    }

    // How far Part at At (in region InRegion) must move down to touch nothing: its nodes keep NodePad from the nodes
    // of its own region, and its whole extent, swept from SweepX when it slid there, RegionGap from every other region.
    float NeedDown(const FPart& Part, const FVector2D& At, int32 InRegion, float SweepX) const
    {
        float Need = 0.0f;
        FBox2D Extent(ForceInit);
        for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
        {
            const FBox2D Box = BoxAt(Part.Nodes[Index], At + Part.At[Index]);
            Extent += Box;
            const FBox2D Grown(Box.Min - FVector2D(K.NodePad), Box.Max + FVector2D(K.NodePad));
            for (int32 Other = 0; Other < PlacedBox.Num(); ++Other)
            {
                if (PlacedRegion[Other] == InRegion && Cross(Grown, PlacedBox[Other]))
                {
                    Need = FMath::Max(Need, static_cast<float>(PlacedBox[Other].Max.Y + K.RowGap - Box.Min.Y));
                }
            }
        }
        if (Extent.bIsValid && InRegion != Floating)
        {
            const FBox2D* OwnRegionBox = RegionBox.Find(InRegion);
            const FBox2D GrownRegion(Extent.Min - FVector2D(K.RegionGap), Extent.Max + FVector2D(K.RegionGap));
            const FBox2D GrownTight(Extent.Min - FVector2D(K.NodePad), Extent.Max + FVector2D(K.NodePad));
            for (const TPair<int32, FBox2D>& Other : RegionBox)
            {
                if (Other.Key == InRegion)
                {
                    continue;
                }
                // Only relax RegionGap -> NodePad against LOCKED comment obstacles (Other.Key == Floating)
                // that already sit within RegionGap of InRegion on the existing graph. Movable regions keep
                // full RegionGap so TryPushDown pushes them down cleanly instead of crowding them.
                bool bAlreadyClose = false;
                if (Other.Key == Floating && OwnRegionBox && OwnRegionBox->bIsValid)
                {
                    const FBox2D OwnGrown(OwnRegionBox->Min - FVector2D(K.RegionGap), OwnRegionBox->Max + FVector2D(K.RegionGap));
                    bAlreadyClose = Cross(OwnGrown, Other.Value);
                }
                const FBox2D& CheckBox = bAlreadyClose ? GrownTight : GrownRegion;
                const float Pad = bAlreadyClose ? K.NodePad : K.RegionGap;
                if (Cross(CheckBox, Other.Value))
                {
                    Need = FMath::Max(Need, static_cast<float>(Other.Value.Max.Y + Pad - Extent.Min.Y));
                }
            }
            // A row that slid here: its white line, from where it started, must not run through another region.
            FBox2D Band(ForceInit);
            for (int32 Index = 0; Index < Part.Nodes.Num() && SweepX < TNumericLimits<float>::Max(); ++Index)
            {
                if (IsExecShape(P.Shapes[Part.Nodes[Index]]))
                {
                    Band += BoxAt(Part.Nodes[Index], At + Part.At[Index]);
                }
            }
            if (Band.bIsValid)
            {
                Band.Min.X = FMath::Min(Band.Min.X, static_cast<double>(SweepX));
                for (const TPair<int32, FBox2D>& Other : RegionBox)
                {
                    if (Other.Key != InRegion && Cross(Band, Other.Value))
                    {
                        Need = FMath::Max(Need, 1.0f);
                    }
                }
            }
        }
        return Need;
    }

    // How far Part at At must move down to clear ONLY placed boxes of its own region.
    float NeedDownOwnRegion(const FPart& Part, const FVector2D& At, int32 InRegion) const
    {
        float Need = 0.0f;
        for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
        {
            const FBox2D Box = BoxAt(Part.Nodes[Index], At + Part.At[Index]);
            const FBox2D Grown(Box.Min - FVector2D(K.NodePad), Box.Max + FVector2D(K.NodePad));
            for (int32 Other = 0; Other < PlacedBox.Num(); ++Other)
            {
                if (PlacedRegion[Other] == InRegion && Cross(Grown, PlacedBox[Other]))
                {
                    Need = FMath::Max(Need, static_cast<float>(PlacedBox[Other].Max.Y + K.RowGap - Box.Min.Y));
                }
            }
        }
        return Need;
    }

    // How far Part at At must move down to clear unpushable blockers: already-settled own-region nodes,
    // own-region nodes at/above PushLine or inside locked obstacles, unowned obstacles, and other regions
    // whose top lies at or above PushLine. Fixed own-region nodes strictly below PushLine are left for
    // PushRoomDown so secondary branches sit cleanly below their primary branch instead of dropping past
    // the entire lower graph.
    float NeedDownFixed(const FPart& Part, const FVector2D& At, int32 InRegion, float PushLine) const
    {
        float Need = 0.0f;
        const TSet<int32> InPart(Part.Nodes);
        for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
        {
            const FBox2D Box = BoxAt(Part.Nodes[Index], At + Part.At[Index]);
            const FBox2D Grown(Box.Min - FVector2D(K.NodePad), Box.Max + FVector2D(K.NodePad));
            for (int32 Node = 0; Node < Count; ++Node)
            {
                if (!IsPlaced(Node) || InPart.Contains(Node) || Region[Node] != InRegion)
                {
                    continue;
                }
                const FBox2D OtherBox = BoxAt(Node, Pos[Node]);
                const bool bUnpushableOwn = IsFree(Node) || OtherBox.Min.Y <= PushLine || IsInsideLockedObstacle(Node);
                if (bUnpushableOwn && Cross(Grown, OtherBox))
                {
                    Need = FMath::Max(Need, static_cast<float>(OtherBox.Max.Y + K.RowGap - Box.Min.Y));
                }
            }
        }
        FBox2D Extent(ForceInit);
        for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
        {
            Extent += BoxAt(Part.Nodes[Index], At + Part.At[Index]);
        }
        if (Extent.bIsValid && InRegion != Floating)
        {
            const FBox2D Grown(Extent.Min - FVector2D(K.RegionGap), Extent.Max + FVector2D(K.RegionGap));
            for (const TPair<int32, FBox2D>& Other : RegionBox)
            {
                if (Other.Key != InRegion && (Other.Key < 0 || Other.Value.Min.Y <= PushLine) && Cross(Grown, Other.Value))
                {
                    Need = FMath::Max(Need, static_cast<float>(Other.Value.Max.Y + K.RegionGap - Extent.Min.Y));
                }
            }
        }
        return Need;
    }

    bool HasPendingFreeInRegion(int32 QueryRegion) const
    {
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (Region[Node] == QueryRegion && IsFree(Node) && !Settled.Contains(Node))
            {
                return true;
            }
        }
        return false;
    }

    bool IsPlaced(int32 Node) const
    {
        return Done[Node] && (!IsFree(Node) || Settled.Contains(Node));
    }

    struct FSnapshot
    {
        TArray<FVector2D> Pos;
        TArray<FBox2D> Obstacles;
        TArray<FRowBreak> Breaks;
    TSet<int32> TerminalRows;
    };
    FSnapshot Save() const
    {
        return FSnapshot{Pos, ObstacleAt, Breaks};
    }
    void Restore(const FSnapshot& Snapshot)
    {
        Pos = Snapshot.Pos;
        ObstacleAt = Snapshot.Obstacles;
        Breaks = Snapshot.Breaks;
        RebuildPlaced();
    }

    bool IsInsideLockedObstacle(int32 Node) const
    {
        if (!IsPlaced(Node))
        {
            return false;
        }
        const FBox2D Box = BoxAt(Node, Pos[Node]);
        const FVector2D Center = Box.GetCenter();
        for (int32 Index = 0; Index < ObstacleAt.Num(); ++Index)
        {
            const int32 Owner = P.ObstacleOwner.IsValidIndex(Index) ? P.ObstacleOwner[Index] : INDEX_NONE;
            if (Owner == INDEX_NONE && ObstacleAt[Index].IsInsideOrOn(Center))
            {
                return true;
            }
        }
        return false;
    }

    // Makes room for Part at Want the way a person does: what lies below Line (the row's white line, or the top of the
    // reader a value block goes beside) and is in the way moves down, so the new nodes keep their line. Every node of
    // the part's own region whose top is below the highest node in the way moves down by one amount, so that region keeps
    // its shape; another region in the way moves down whole, and so does any region the moved nodes would then run into.
    // Nothing moves (false) when something in the way reaches up to the line (a node of the row itself, or a region
    // beside it), or is an obstacle no node owns.
    bool PushRoomDown(const FPart& Part, const FVector2D& Want, int32 InRegion, float Line)
    {
        if (Part.Nodes.Num() == 0)
        {
            return false;
        }
        const TSet<int32> InPart(Part.Nodes);
        TArray<FBox2D> PartBoxes;
        FBox2D Extent(ForceInit);
        for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
        {
            PartBoxes.Add(BoxAt(Part.Nodes[Index], Want + Part.At[Index]));
            Extent += PartBoxes.Last();
        }
        // What is in the way, as NeedDown sees it: nodes of the part's own region within NodePad of a part node, and
        // other regions within RegionGap of the part's extent.
        float Cut = TNumericLimits<float>::Max();
        float Down = 0.0f;
        bool bOwnRegion = false;
        TSet<int32> MoveRegions;
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (!IsPlaced(Node) || InPart.Contains(Node) || Region[Node] != InRegion)
            {
                continue;
            }
            const FBox2D Box = BoxAt(Node, Pos[Node]);
            for (const FBox2D& Mine : PartBoxes)
            {
                if (Cross(FBox2D(Mine.Min - FVector2D(K.NodePad), Mine.Max + FVector2D(K.NodePad)), Box))
                {
                    if (Box.Min.Y <= Line)
                    {
                        return false;
                    }
                    bOwnRegion = true;
                    Cut = FMath::Min(Cut, static_cast<float>(Box.Min.Y));
                    Down = FMath::Max(Down, static_cast<float>(Mine.Max.Y + K.LaneGap - Box.Min.Y));
                }
            }
        }
        TSet<int32> MoveLockedObstacles;
        const auto AddLockedObstacleToMove = [&](int32 ObsIndex) -> bool
        {
            if (MoveLockedObstacles.Contains(ObsIndex))
            {
                return true;
            }
            const FBox2D& Obs = ObstacleAt[ObsIndex];
            if (!Obs.bIsValid || Obs.Min.Y <= Line)
            {
                return false;
            }
            // Reject if any node inside this locked comment box belongs to the active region or lies above Line.
            // Also require at least one placed node inside the obstacle so pure synthetic/empty obstacles
            // (not real comment boxes) remain immovable barriers.
            int32 ContainedNodes = 0;
            for (int32 Node = 0; Node < Count; ++Node)
            {
                if (!IsPlaced(Node) || InPart.Contains(Node))
                {
                    continue;
                }
                const FBox2D NodeBox = BoxAt(Node, Pos[Node]);
                if (Cross(NodeBox, Obs))
                {
                    if (Region[Node] == InRegion || NodeBox.Min.Y <= Line)
                    {
                        return false;
                    }
                    ++ContainedNodes;
                    MoveRegions.Add(Region[Node]);
                }
            }
            if (ContainedNodes == 0)
            {
                return false;
            }
            MoveLockedObstacles.Add(ObsIndex);
            Cut = FMath::Min(Cut, static_cast<float>(Obs.Min.Y));
            return true;
        };
        for (int32 Index = 0; Index < ObstacleAt.Num(); ++Index)
        {
            const int32 Owner = P.ObstacleOwner.IsValidIndex(Index) ? P.ObstacleOwner[Index] : INDEX_NONE;
            if (Owner == INDEX_NONE && Cross(FBox2D(Extent.Min - FVector2D(K.RegionGap), Extent.Max + FVector2D(K.RegionGap)), ObstacleAt[Index]))
            {
                if (!AddLockedObstacleToMove(Index))
                {
                    return false;
                }
                Down = FMath::Max(Down, static_cast<float>(Extent.Max.Y + K.RegionGap + 1.0f - ObstacleAt[Index].Min.Y));
            }
        }
        const FBox2D Grown(Extent.Min - FVector2D(K.RegionGap), Extent.Max + FVector2D(K.RegionGap));
        for (const TPair<int32, FBox2D>& Other : RegionBox)
        {
            if (Other.Key == InRegion || !Cross(Grown, Other.Value))
            {
                continue;
            }
            if (Other.Value.Min.Y <= Line)
            {
                return false;
            }
            MoveRegions.Add(Other.Key);
            Cut = FMath::Min(Cut, static_cast<float>(Other.Value.Min.Y));
            Down = FMath::Max(Down, static_cast<float>(Extent.Max.Y + K.RegionGap + 1.0f - Other.Value.Min.Y));
        }
        if (Down <= 0.0f)
        {
            return false;
        }
        if (bOwnRegion)
        {
            // Everything of the own region below the cut moves, and every other region lying wholly below the cut that
            // a moved node would come near goes with it (found below).
            for (const TPair<int32, FBox2D>& Other : RegionBox)
            {
                if (Other.Key != InRegion && Other.Value.Min.Y >= Cut && Other.Value.Min.X < Extent.Max.X + K.RegionGap &&
                    Other.Value.Max.X > Extent.Min.X - K.RegionGap)
                {
                    MoveRegions.Add(Other.Key);
                }
            }
        }
        const auto Moves = [&](int32 Node)
        {
            return !InPart.Contains(Node) && IsPlaced(Node) &&
                   ((bOwnRegion && Region[Node] == InRegion && Pos[Node].Y >= Cut) || MoveRegions.Contains(Region[Node]));
        };
        // A moved node that would now come near one that stays drags that one's region along, when it lies wholly
        // below the cut; anything else it would hit means there is no clean way to make room.
        for (int32 Round = 0; Round < 64; ++Round)
        {
            int32 Hit = INDEX_NONE;
            for (int32 Node = 0; Node < Count && Hit == INDEX_NONE; ++Node)
            {
                if (!Moves(Node))
                {
                    continue;
                }
                const FBox2D Before = BoxAt(Node, Pos[Node]);
                const FBox2D After = Before.ShiftBy(FVector2D(0.0f, Down));
                const FBox2D Near(After.Min - FVector2D(K.NodePad), After.Max + FVector2D(K.NodePad));
                const FBox2D WasNear(Before.Min - FVector2D(K.NodePad), Before.Max + FVector2D(K.NodePad));
                const FBox2D NearRegion(After.Min - FVector2D(K.RegionGap), After.Max + FVector2D(K.RegionGap));
                const FBox2D WasNearRegion(Before.Min - FVector2D(K.RegionGap), Before.Max + FVector2D(K.RegionGap));
                for (int32 Other = 0; Other < Count; ++Other)
                {
                    if (Other != Node && IsPlaced(Other) && !InPart.Contains(Other) && !Moves(Other))
                    {
                        const FBox2D Box = BoxAt(Other, Pos[Other]);
                        const bool bNewOverlap = !Cross(Before, Box) && Cross(After, Box);
                        const bool bNewPadHit = Cross(Near, Box) && !Cross(WasNear, Box);
                        const bool bNewRegionHit = Region[Other] != Region[Node] && Cross(NearRegion, Box) && !Cross(WasNearRegion, Box);
                        if (bNewOverlap || bNewPadHit || bNewRegionHit)
                        {
                            Hit = Other;
                            break;
                        }
                    }
                }
                for (int32 ObsIndex = 0; ObsIndex < ObstacleAt.Num(); ++ObsIndex)
                {
                    const int32 Owner = P.ObstacleOwner.IsValidIndex(ObsIndex) ? P.ObstacleOwner[ObsIndex] : INDEX_NONE;
                    if (Owner != INDEX_NONE || MoveLockedObstacles.Contains(ObsIndex) || !ObstacleAt[ObsIndex].bIsValid)
                    {
                        continue;
                    }
                    if (!Cross(Before, ObstacleAt[ObsIndex]) && Cross(NearRegion, ObstacleAt[ObsIndex]))
                    {
                        if (!AddLockedObstacleToMove(ObsIndex))
                        {
                            return false;
                        }
                    }
                }
            }
            // Also cascade any locked obstacle being pushed into lower locked obstacles or lower regions.
            bool bCascadedObs = false;
            TArray<int32> ObsSnapshot = MoveLockedObstacles.Array();
            for (const int32 ObsIndex : ObsSnapshot)
            {
                const FBox2D BeforeObs = ObstacleAt[ObsIndex];
                const FBox2D AfterObs = BeforeObs.ShiftBy(FVector2D(0.0f, Down));
                const FBox2D NearObs(AfterObs.Min - FVector2D(K.RegionGap), AfterObs.Max + FVector2D(K.RegionGap));
                for (int32 OtherObs = 0; OtherObs < ObstacleAt.Num(); ++OtherObs)
                {
                    const int32 Owner = P.ObstacleOwner.IsValidIndex(OtherObs) ? P.ObstacleOwner[OtherObs] : INDEX_NONE;
                    if (Owner != INDEX_NONE || MoveLockedObstacles.Contains(OtherObs) || !ObstacleAt[OtherObs].bIsValid)
                    {
                        continue;
                    }
                    if (Cross(NearObs, ObstacleAt[OtherObs]))
                    {
                        if (!AddLockedObstacleToMove(OtherObs))
                        {
                            return false;
                        }
                        bCascadedObs = true;
                    }
                }
                for (const TPair<int32, FBox2D>& OtherReg : RegionBox)
                {
                    if (OtherReg.Key == InRegion || MoveRegions.Contains(OtherReg.Key))
                    {
                        continue;
                    }
                    if (Cross(NearObs, OtherReg.Value))
                    {
                        if (OtherReg.Value.Min.Y < Cut)
                        {
                            return false;
                        }
                        MoveRegions.Add(OtherReg.Key);
                        bCascadedObs = true;
                    }
                }
            }
            if (Hit == INDEX_NONE && !bCascadedObs)
            {
                break;
            }
            if (Hit != INDEX_NONE)
            {
                const FBox2D* HitRegion = RegionBox.Find(Region[Hit]);
                if (Region[Hit] == InRegion || !HitRegion || HitRegion->Min.Y < Cut || Round == 63)
                {
                    return false;
                }
                MoveRegions.Add(Region[Hit]);
            }
            else if (Round == 63)
            {
                return false;
            }
        }
        TSet<int32> Moved;
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (Moves(Node))
            {
                // Allow moving a node inside a locked obstacle only if that entire locked obstacle moves with it.
                bool bInsideUnmovedLockedObs = false;
                const FBox2D NodeBox = BoxAt(Node, Pos[Node]);
                for (int32 ObsIndex = 0; ObsIndex < ObstacleAt.Num(); ++ObsIndex)
                {
                    const int32 Owner = P.ObstacleOwner.IsValidIndex(ObsIndex) ? P.ObstacleOwner[ObsIndex] : INDEX_NONE;
                    if (Owner == INDEX_NONE && !MoveLockedObstacles.Contains(ObsIndex) && ObstacleAt[ObsIndex].bIsValid &&
                        Cross(NodeBox, ObstacleAt[ObsIndex]))
                    {
                        bInsideUnmovedLockedObs = true;
                        break;
                    }
                }
                if (bInsideUnmovedLockedObs)
                {
                    return false;
                }
                Moved.Add(Node);
            }
        }
        for (const int32 Node : Moved)
        {
            Pos[Node].Y += Down;
        }
        for (int32 Index = 0; Index < ObstacleAt.Num(); ++Index)
        {
            const int32 Owner = P.ObstacleOwner.IsValidIndex(Index) ? P.ObstacleOwner[Index] : INDEX_NONE;
            if (Moved.Contains(Owner) || MoveLockedObstacles.Contains(Index))
            {
                ObstacleAt[Index] = ObstacleAt[Index].ShiftBy(FVector2D(0.0f, Down));
            }
        }
        for (FRowBreak& Each : Breaks)
        {
            if (Moved.Contains(P.Links[Each.Link].From))
            {
                Each.A.Y += Down;
                Each.B.Y += Down;
            }
        }
        RebuildPlaced();
        return true;
    }

    // Puts Part's local origin at Want. With Line set (a row going on from a node, a value beside its reader, or a
    // branch/row-break belonging to this region), what lies below that line and is in the way moves down (PushRoomDown)
    // so an event stays cohesive instead of jumping below other events. With bSlide a row that goes on from a node may
    // keep its white line level by moving right when a free spot is near enough and no other region lies between.
    // Whatever is still in the way after that moves Part down until it touches nothing (NeedDown).
    FVector2D PlaceBlock(const FPart& Part, FVector2D Want, bool bSlide = false, float Line = NoLine, bool bCohesivePush = false)
    {
        constexpr float SlideStep = 32.0f;
        constexpr float MaxSlide = 1600.0f;
        constexpr float PreferredSlideLimit = 480.0f;
        const int32 InRegion = Part.Nodes.Num() > 0 ? Region[Part.Nodes[0]] : INDEX_NONE;
        const float Left = Part.Nodes.Num() > 0 ? static_cast<float>(Want.X + Bounds(P, Part).Min.X) : static_cast<float>(Want.X);

        auto TryPushDown = [&](const FVector2D& Target, float PushLine) -> bool
        {
            if (!K.bAllowMovingExisting || PushLine <= NoLine || InRegion == Floating)
            {
                return false;
            }
            if (NeedDown(Part, Target, InRegion, TNumericLimits<float>::Max()) <= 0.0f)
            {
                return true;
            }
            const FSnapshot Before = Save();
            if (PushRoomDown(Part, Target, InRegion, PushLine) &&
                NeedDown(Part, Target, InRegion, TNumericLimits<float>::Max()) <= 0.0f)
            {
                return true;
            }
            Restore(Before);
            return false;
        };

        auto TrySlideRight = [&](float SlideLimit, bool bCheckLaneGuard) -> bool
        {
            if (!bSlide)
            {
                return false;
            }
            const FBox2D PartExtent = Bounds(P, Part);
            for (float Slide = 0.0f; Slide <= SlideLimit; Slide += SlideStep)
            {
                const FVector2D Candidate = Want + FVector2D(Slide, 0.0f);
                if (NeedDown(Part, Candidate, InRegion, Left) <= 0.0f)
                {
                    if (bCheckLaneGuard && Slide > 0.0f && PartExtent.bIsValid)
                    {
                        const double CandidateBottom = Candidate.Y + PartExtent.Max.Y;
                        bool bBlocksPendingEvent = false;
                        for (const TPair<int32, FBox2D>& Other : RegionBox)
                        {
                            if (Other.Key != InRegion && Other.Key >= 0 && HasPendingFreeInRegion(Other.Key) &&
                                Other.Value.Min.Y > Line && CandidateBottom + K.RegionGap > Other.Value.Min.Y)
                            {
                                bBlocksPendingEvent = true;
                                break;
                            }
                        }
                        if (bBlocksPendingEvent)
                        {
                            return false;
                        }
                    }
                    Want.X += Slide;
                    return true;
                }
            }
            return false;
        };

        bool bPlaced = NeedDown(Part, Want, InRegion, TNumericLimits<float>::Max()) <= 0.0f;
        if (!bPlaced && !bCohesivePush)
        {
            if (K.bPreferSlideBeforePush && bSlide)
            {
                bPlaced = TrySlideRight(PreferredSlideLimit, true) || TryPushDown(Want, Line) || TrySlideRight(MaxSlide, false);
            }
            else
            {
                bPlaced = TryPushDown(Want, Line) || TrySlideRight(MaxSlide, false);
            }
        }
        if (!bPlaced && K.bAllowMovingExisting && Line > NoLine && InRegion != Floating)
        {
            FVector2D Cohesive = Want;
            for (int32 Step = 0; Step < 400; ++Step)
            {
                const float FixedDown = NeedDownFixed(Part, Cohesive, InRegion, Line);
                if (FixedDown <= 0.0f)
                {
                    break;
                }
                Cohesive.Y += FixedDown;
            }
            if (TryPushDown(Cohesive, Line))
            {
                Want = Cohesive;
                bPlaced = true;
            }
        }
        if (!bPlaced)
        {
            for (int32 Step = 0; Step < 400; ++Step)
            {
                const float Down = NeedDown(Part, Want, InRegion, TNumericLimits<float>::Max());
                if (Down <= 0.0f)
                {
                    break;
                }
                Want.Y += Down;
            }
        }
        for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
        {
            const int32 Node = Part.Nodes[Index];
            Pos[Node] = Want + Part.At[Index];
            Done[Node] = true;
            Settled.Add(Node);
            if (InRegion == Floating)
            {
                FloatingNodes.Add(Node);
            }
            AddPlaced(BoxAt(Node, Pos[Node]), InRegion);
        }
        return Want;
    }

    // A new chain put between two nodes that stay (A -> new -> B): everything of A's region right of A moves right
    // as far as the chain needs, so B follows it; nothing else moves. Stops before locked obstacles (unrelated
    // comment boxes) so prefixes with clear space can still shift right without touching locked comments; if the
    // prefix is tight against a locked comment and A is a root event, tries shifting A left instead.
    bool MakeRoom(const FStart& Start, const FPart& Part, const TArray<int32>& Row, FVector2D& Want)
    {
        if (!K.bAllowMovingExisting || Start.Link == INDEX_NONE || Start.bSide || Start.bBreak || Row.Num() == 0)
        {
            return false;
        }
        const int32 From = P.Links[Start.Link].From;
        const float FromLineY = static_cast<float>(Pos[From].Y + ExecLine(P.Shapes[From]));
        int32 Next = INDEX_NONE;
        for (const int32 Link : Out[Row.Last()])
        {
            const FLink& Each = P.Links[Link];
            if (!Each.bExec || IsFree(Each.To) || Region[Each.To] != Region[From] || Pos[Each.To].X <= Pos[From].X)
            {
                continue;
            }
            // Only treat as an inline same-row insert if Next is roughly on the same row, not inside a locked
            // comment box, and not an existing multi-entry merge point (EW-007).
            const float NextLineY = static_cast<float>(Pos[Each.To].Y + ExecLine(P.Shapes[Each.To]));
            if (FMath::Abs(NextLineY - FromLineY) > 160.0f || IsInsideLockedObstacle(Each.To))
            {
                continue;
            }
            bool bMultiEntryMerge = false;
            for (const int32 InLink : In[Each.To])
            {
                const FLink& InWire = P.Links[InLink];
                if (InWire.bExec && InWire.From != Row.Last() && !Part.Nodes.Contains(InWire.From))
                {
                    bMultiEntryMerge = true;
                    break;
                }
            }
            if (bMultiEntryMerge)
            {
                continue;
            }
            Next = Each.To;
            break;
        }
        if (Next == INDEX_NONE)
        {
            return false;
        }
        const float Threshold = Pos[From].X + Width(From);
        // B and what runs after it (every exec path on from B, right of A): stop before locked obstacles
        // so an unrelated downstream comment box does not veto shifting a clear prefix before it (case 02).
        TSet<int32> Shift;
        TArray<int32> Open = {Next};
        while (Open.Num() > 0)
        {
            const int32 Node = Open.Pop(EAllowShrinking::No);
            if (Shift.Contains(Node) || !IsPlaced(Node) || Region[Node] != Region[From] ||
                Pos[Node].X < Threshold || IsInsideLockedObstacle(Node))
            {
                continue;
            }
            Shift.Add(Node);
            for (const int32 Link : Out[Node])
            {
                if (P.Links[Link].bExec)
                {
                    Open.Add(P.Links[Link].To);
                }
            }
        }
        // A value right of A that only nodes moving read moves with them, so its wires do not stretch.
        const auto AddValues = [this, &Shift, From]()
        {
            for (bool bGrew = true; bGrew;)
            {
                bGrew = false;
                for (int32 Node = 0; Node < Count; ++Node)
                {
                    if (Shift.Contains(Node) || !Done[Node] || IsExecShape(P.Shapes[Node]) || Region[Node] != Region[From] ||
                        Pos[Node].X <= Pos[From].X || Out[Node].Num() == 0 || IsInsideLockedObstacle(Node))
                    {
                        continue;
                    }
                    if (!Out[Node].ContainsByPredicate([this, &Shift](int32 Link) { return !Shift.Contains(P.Links[Link].To); }))
                    {
                        Shift.Add(Node);
                        bGrew = true;
                    }
                }
            }
        };
        AddValues();
        const float ClearY = FMath::Max(K.NodePad, K.InputGap) + 1.0f;
        const auto ComputeNeed = [&](const TSet<int32>& ShiftSet) -> float
        {
            float Required = Want.X + Bounds(P, Part).Max.X + K.ExecGap - Pos[Next].X;
            for (const int32 ShiftNode : ShiftSet)
            {
                const FBox2D ShiftBox = BoxAt(ShiftNode, Pos[ShiftNode]);
                const float ClearX = IsExecShape(P.Shapes[ShiftNode]) ? K.ExecGap : K.DataGap;
                for (int32 PartIndex = 0; PartIndex < Part.Nodes.Num(); ++PartIndex)
                {
                    const FBox2D PartBox = BoxAt(Part.Nodes[PartIndex], Want + Part.At[PartIndex]);
                    if (PartBox.Min.Y < ShiftBox.Max.Y + ClearY && ShiftBox.Min.Y < PartBox.Max.Y + ClearY)
                    {
                        Required = FMath::Max(Required, static_cast<float>(PartBox.Max.X + ClearX - ShiftBox.Min.X));
                    }
                }
            }
            return Required;
        };
        float Need = ComputeNeed(Shift);
        if (Need > 0.0f)
        {
            // Check whether shifting Shift right by Need runs into any unshifted same-region node
            // (excluding locked-comment members, which are checked separately below).
            bool bClash = false;
            for (const int32 Node : Shift)
            {
                const FBox2D Was = BoxAt(Node, Pos[Node]);
                const FBox2D WasNear(Was.Min - FVector2D(K.NodePad), Was.Max + FVector2D(K.NodePad));
                const FBox2D Near = WasNear.ShiftBy(FVector2D(Need, 0.0f));
                for (int32 Other = 0; Other < Count && !bClash; ++Other)
                {
                    if (Shift.Contains(Other) || !IsPlaced(Other) || Region[Other] != Region[From] || IsInsideLockedObstacle(Other))
                    {
                        continue;
                    }
                    const FBox2D Box = BoxAt(Other, Pos[Other]);
                    bClash = Cross(Near, Box) && !Cross(WasNear, Box);
                }
            }
            if (bClash)
            {
                Shift.Reset();
                for (int32 Node = 0; Node < Count; ++Node)
                {
                    if (Done[Node] && Region[Node] == Region[From] && Pos[Node].X >= Threshold && !IsInsideLockedObstacle(Node))
                    {
                        Shift.Add(Node);
                    }
                }
                AddValues();
                Need = FMath::Max(Need, ComputeNeed(Shift));
            }

            // Verify the shifted prefix stays clear of all locked obstacles and nodes inside them.
            bool bBlockedByLocked = false;
            for (const int32 Node : Shift)
            {
                if (IsInsideLockedObstacle(Node))
                {
                    bBlockedByLocked = true;
                    break;
                }
                const FBox2D Was = BoxAt(Node, Pos[Node]);
                const FBox2D Shifted = Was.ShiftBy(FVector2D(Need, 0.0f));
                const FBox2D ShiftedPad(Shifted.Min - FVector2D(K.NodePad), Shifted.Max + FVector2D(K.NodePad));
                for (int32 ObsIdx = 0; ObsIdx < ObstacleAt.Num(); ++ObsIdx)
                {
                    const int32 Owner = P.ObstacleOwner.IsValidIndex(ObsIdx) ? P.ObstacleOwner[ObsIdx] : INDEX_NONE;
                    if (Owner == INDEX_NONE && ObstacleAt[ObsIdx].bIsValid && Cross(ShiftedPad, ObstacleAt[ObsIdx]))
                    {
                        bBlockedByLocked = true;
                        break;
                    }
                }
                if (bBlockedByLocked)
                {
                    break;
                }
                for (int32 Other = 0; Other < Count; ++Other)
                {
                    if (Shift.Contains(Other) || !IsPlaced(Other))
                    {
                        continue;
                    }
                    if (IsInsideLockedObstacle(Other) && Cross(ShiftedPad, BoxAt(Other, Pos[Other])))
                    {
                        bBlockedByLocked = true;
                        break;
                    }
                }
                if (bBlockedByLocked)
                {
                    break;
                }
            }

            if (bBlockedByLocked)
            {
                // Right side is tight against a locked comment box: if From is a rootless entry (e.g. EventTick)
                // and not inside a locked obstacle, try shifting From (and its exclusive left-side pure inputs) left.
                bool bFromHasExecIn = false;
                for (const int32 InLink : In[From])
                {
                    if (P.Links[InLink].bExec)
                    {
                        bFromHasExecIn = true;
                        break;
                    }
                }
                if (!bFromHasExecIn && !IsInsideLockedObstacle(From))
                {
                    TSet<int32> LeftShift;
                    LeftShift.Add(From);
                    for (bool bGrew = true; bGrew;)
                    {
                        bGrew = false;
                        for (int32 Node = 0; Node < Count; ++Node)
                        {
                            if (LeftShift.Contains(Node) || !Done[Node] || IsExecShape(P.Shapes[Node]) ||
                                Region[Node] != Region[From] || Out[Node].Num() == 0 || IsInsideLockedObstacle(Node))
                            {
                                continue;
                            }
                            if (!Out[Node].ContainsByPredicate([this, &LeftShift](int32 Link) { return !LeftShift.Contains(P.Links[Link].To); }))
                            {
                                LeftShift.Add(Node);
                                bGrew = true;
                            }
                        }
                    }
                    bool bLeftClear = true;
                    for (const int32 Node : LeftShift)
                    {
                        const FBox2D Shifted = BoxAt(Node, Pos[Node]).ShiftBy(FVector2D(-Need, 0.0f));
                        const FBox2D ShiftedPad(Shifted.Min - FVector2D(K.NodePad), Shifted.Max + FVector2D(K.NodePad));
                        for (int32 Other = 0; Other < Count; ++Other)
                        {
                            if (!LeftShift.Contains(Other) && IsPlaced(Other) && Cross(ShiftedPad, BoxAt(Other, Pos[Other])))
                            {
                                bLeftClear = false;
                                break;
                            }
                        }
                        if (!bLeftClear)
                        {
                            break;
                        }
                        for (int32 ObsIdx = 0; ObsIdx < ObstacleAt.Num(); ++ObsIdx)
                        {
                            const int32 Owner = P.ObstacleOwner.IsValidIndex(ObsIdx) ? P.ObstacleOwner[ObsIdx] : INDEX_NONE;
                            if (!LeftShift.Contains(Owner) && ObstacleAt[ObsIdx].bIsValid && Cross(ShiftedPad, ObstacleAt[ObsIdx]))
                            {
                                bLeftClear = false;
                                break;
                            }
                        }
                        if (!bLeftClear)
                        {
                            break;
                        }
                    }
                    if (bLeftClear)
                    {
                        for (const int32 Node : LeftShift)
                        {
                            Pos[Node].X -= Need;
                        }
                        for (int32 Index = 0; Index < ObstacleAt.Num(); ++Index)
                        {
                            const int32 Owner = P.ObstacleOwner.IsValidIndex(Index) ? P.ObstacleOwner[Index] : INDEX_NONE;
                            if (LeftShift.Contains(Owner))
                            {
                                ObstacleAt[Index] = ObstacleAt[Index].ShiftBy(FVector2D(-Need, 0.0f));
                            }
                        }
                        Want.X -= Need;
                        RebuildPlaced();
                        return true;
                    }
                }
                return false;
            }

            for (const int32 Node : Shift)
            {
                Pos[Node].X += Need;
            }
            for (int32 Index = 0; Index < ObstacleAt.Num(); ++Index)
            {
                const int32 Owner = P.ObstacleOwner.IsValidIndex(Index) ? P.ObstacleOwner[Index] : INDEX_NONE;
                if (Shift.Contains(Owner))
                {
                    ObstacleAt[Index] = ObstacleAt[Index].ShiftBy(FVector2D(Need, 0.0f));
                }
            }
            RebuildPlaced();
        }
        return true;
    }

    bool IsExecReachable(int32 FromNode, int32 TargetNode) const
    {
        if (FromNode == TargetNode)
        {
            return true;
        }
        TSet<int32> Visited;
        TArray<int32> Open = {FromNode};
        Visited.Add(FromNode);
        while (Open.Num() > 0)
        {
            const int32 Cur = Open.Pop(EAllowShrinking::No);
            for (const int32 Link : Out[Cur])
            {
                const FLink& Each = P.Links[Link];
                if (!Each.bExec || !IsExecShape(P.Shapes[Each.To]))
                {
                    continue;
                }
                if (Each.To == TargetNode)
                {
                    return true;
                }
                if (!Visited.Contains(Each.To))
                {
                    Visited.Add(Each.To);
                    Open.Add(Each.To);
                }
            }
        }
        return false;
    }

    bool IsReachableFromDoneExecWithout(int32 Node, int32 SkipNode) const
    {
        TSet<int32> Visited;
        TArray<int32> Open = {Node};
        Visited.Add(Node);
        Visited.Add(SkipNode);
        while (Open.Num() > 0)
        {
            const int32 Cur = Open.Pop(EAllowShrinking::No);
            for (const int32 Link : In[Cur])
            {
                const FLink& Each = P.Links[Link];
                if (!Each.bExec || !IsExecShape(P.Shapes[Each.From]) || Visited.Contains(Each.From))
                {
                    continue;
                }
                if (Done[Each.From])
                {
                    return true;
                }
                Visited.Add(Each.From);
                Open.Add(Each.From);
            }
        }
        return false;
    }

    bool HasUnplacedAcyclicExecPredecessor(int32 TargetNode) const
    {
        if (!IsFree(TargetNode) || Done[TargetNode] || P.Shapes[TargetNode].ExecOut.Num() == 0)
        {
            return false;
        }
        int32 ExecInCount = 0;
        for (const int32 Link : In[TargetNode])
        {
            if (P.Links[Link].bExec)
            {
                ++ExecInCount;
            }
        }
        if (ExecInCount < 2)
        {
            return false;
        }
        for (const int32 Link : In[TargetNode])
        {
            const FLink& Each = P.Links[Link];
            if (!Each.bExec || Done[Each.From] || !IsFree(Each.From) || Region[Each.From] != Region[TargetNode])
            {
                continue;
            }
            if (!IsExecReachable(TargetNode, Each.From) && IsReachableFromDoneExecWithout(Each.From, TargetNode))
            {
                return true;
            }
        }
        return false;
    }

    void FlushDeferredMerges()
    {
        for (int32 Index = DeferredMerges.Num() - 1; Index >= 0; --Index)
        {
            if (Done[DeferredMerges[Index].Node])
            {
                DeferredMergeNodes.Remove(DeferredMerges[Index].Node);
                DeferredMerges.RemoveAt(Index);
            }
        }
        if (DeferredMerges.Num() == 0)
        {
            return;
        }
        // Release any deferred merge whose reachable acyclic sibling branches are all placed.
        for (int32 Index = 0; Index < DeferredMerges.Num();)
        {
            const FStart& Entry = DeferredMerges[Index];
            const bool bRegionMatches = Floating == INDEX_NONE || Region[Entry.Node] == Floating;
            if (bRegionMatches && !HasUnplacedAcyclicExecPredecessor(Entry.Node))
            {
                Queue.Insert(Entry, 0);
                DeferredMergeNodes.Remove(Entry.Node);
                DeferredMerges.RemoveAt(Index);
            }
            else
            {
                ++Index;
            }
        }
        // Never leave a deferred merge stranded when the current floating region or whole queue runs dry.
        const bool bFloatingDrained = Floating != INDEX_NONE && (Queue.Num() == 0 || Region[Queue[0].Node] != Floating);
        if (Queue.Num() == 0 || bFloatingDrained)
        {
            for (int32 Index = 0; Index < DeferredMerges.Num(); ++Index)
            {
                if (Floating == INDEX_NONE || Region[DeferredMerges[Index].Node] == Floating)
                {
                    Queue.Insert(DeferredMerges[Index], 0);
                    DeferredMergeNodes.Remove(DeferredMerges[Index].Node);
                    DeferredMerges.RemoveAt(Index);
                    break;
                }
            }
        }
    }

    void Drain()
    {
        while (Queue.Num() > 0)
        {
            const FStart Start = Queue[0];
            Queue.RemoveAt(0);
            if (!Done[Start.Node])
            {
                if (Start.Link == INDEX_NONE && Floating == INDEX_NONE && !RegionBox.Contains(Region[Start.Node]))
                {
                    Floating = Region[Start.Node];
                    FloatingNodes.Reset();
                    FloatingBreaks = Breaks.Num();
                }
                PlaceRow(Start);
            }
            FlushDeferredMerges();
            if (Floating != INDEX_NONE && (Queue.Num() == 0 || Region[Queue[0].Node] != Floating))
            {
                SettleFloating();
                FlushDeferredMerges();
            }
        }
    }

    // The new event's region, laid out among itself, moves down as one until it keeps RegionGap from every other.
    void SettleFloating()
    {
        FBox2D Box(ForceInit);
        for (const int32 Node : FloatingNodes)
        {
            Box += BoxAt(Node, Pos[Node]);
        }
        float Down = 0.0f;
        for (int32 Step = 0; Box.bIsValid && Step < 400; ++Step)
        {
            const FBox2D Moved = Box.ShiftBy(FVector2D(0.0f, Down));
            const FBox2D Grown(Moved.Min - FVector2D(K.RegionGap), Moved.Max + FVector2D(K.RegionGap));
            float Need = 0.0f;
            for (const TPair<int32, FBox2D>& Other : RegionBox)
            {
                if (Other.Key != Floating && Cross(Grown, Other.Value))
                {
                    Need = FMath::Max(Need, static_cast<float>(Other.Value.Max.Y + K.RegionGap - Moved.Min.Y));
                }
            }
            if (Need <= 0.0f)
            {
                break;
            }
            Down += Need;
        }
        for (const int32 Node : FloatingNodes)
        {
            Pos[Node].Y += Down;
        }
        for (int32 Index = FloatingBreaks; Index < Breaks.Num(); ++Index)
        {
            Breaks[Index].A.Y += Down;
            Breaks[Index].B.Y += Down;
        }
        if (Box.bIsValid)
        {
            NextRootY = FMath::Max(NextRootY, static_cast<float>(Box.Max.Y + Down + K.RowGap));
        }
        Floating = INDEX_NONE;
        FloatingNodes.Reset();
        RebuildPlaced();
    }

    // One row from Start.Node along the first exec output of each node, with the data each node reads.
    void PlaceRow(const FStart& Start)
    {
        FPart Part;
        TArray<int32> Row;
        TArray<FStart> Branches;
        FStart Break;
        float Band = 0.0f;
        float PrevRight = 0.0f;
        TArray<FBox2D> Local;
        int32 Node = Start.Node;
        int32 InLink = Start.Link;
        // Flexible, structure-aware row breaking:
        // 1. Never strand a finishing tail just because it has >5 small nodes: if the remaining primary exec
        //    chain terminates within FinishGrace (up to 40% of MaxRowWidth), finish the row cleanly.
        // 2. Keep tightly coupled same-group bursts together (direct data handoff, shared pure producer, or
        //    consecutive compact registration/setter nodes) while within EffectiveGrace.
        // 3. When already in the soft window (>=82% of MaxRowWidth) and a long chain still lies ahead, break
        //    opportunistically at a quiet low-density boundary rather than cutting mid-calculation later.
        const auto IsTightlyCoupled = [&](const int32 PrevNode, const int32 NextNode) -> bool
        {
            if (PrevNode == INDEX_NONE || NextNode == INDEX_NONE)
            {
                return false;
            }
            TSet<int32> PrevProducers;
            for (const int32 PrevInLink : In[PrevNode])
            {
                const FLink& Wire = P.Links[PrevInLink];
                if (!Wire.bExec && !Wire.bDelegate)
                {
                    PrevProducers.Add(Wire.From);
                }
            }
            int32 NextDataInputs = 0;
            for (const int32 NextInLink : In[NextNode])
            {
                const FLink& Wire = P.Links[NextInLink];
                if (Wire.bExec || Wire.bDelegate)
                {
                    continue;
                }
                ++NextDataInputs;
                if (Wire.From == PrevNode || PrevProducers.Contains(Wire.From))
                {
                    return true;
                }
            }
            const bool bCompactPair =
                P.Shapes[PrevNode].Width <= 260.0f && P.Shapes[NextNode].Width <= 260.0f &&
                PrevProducers.Num() <= 2 && NextDataInputs <= 2;
            return bCompactPair;
        };
        const auto CountLocalPureInputs = [&](const int32 TargetNode) -> int32
        {
            int32 PureInputs = 0;
            for (const int32 TargetInLink : In[TargetNode])
            {
                const FLink& Wire = P.Links[TargetInLink];
                if (!Wire.bExec && !Wire.bDelegate && !Done[Wire.From] && IsFree(Wire.From) && !IsExecShape(P.Shapes[Wire.From]))
                {
                    ++PureInputs;
                }
            }
            return PureInputs;
        };
        float SharedApproachWidth = 0.0f;
        const auto ShouldBreakRow = [&](const int32 BreakCandidate, const float CandidateRight) -> bool
        {
            if (Row.Num() == 0)
            {
                return false;
            }
            const float EffectiveGrace = FMath::Min(K.RowBreakTailGrace, K.MaxRowWidth * 0.30f);
            // A shared input corridor consumes width without adding logic. Count a
            // bounded amount toward finishing the current chain, so a short tail
            // does not force a return wire across every branch in the row.
            const float CorridorGrace = K.MaxRowWidth >= FParams().MaxRowWidth
                ? FMath::Min(SharedApproachWidth, K.RowBreakTailGrace) : 0.0f;
            const float FinishGrace = FMath::Min(K.RowBreakTailGrace * 1.35f, K.MaxRowWidth * 0.40f) + CorridorGrace;
            const float SoftWindowStart = K.MaxRowWidth * 0.82f;
            if (CandidateRight < SoftWindowStart)
            {
                return false;
            }

            // Measure the remaining primary exec chain from BreakCandidate (no rigid 5-node cap).
            float TailWidth = 0.0f;
            bool bTailExceedsFinishGrace = false;
            int32 Cur = BreakCandidate;
            TSet<int32> Seen;
            while (Cur != INDEX_NONE && !Seen.Contains(Cur))
            {
                Seen.Add(Cur);
                if (Done[Cur] || !IsFree(Cur) || !IsExecShape(P.Shapes[Cur]))
                {
                    break;
                }
                TailWidth += K.ExecGap + P.Shapes[Cur].Width;
                if ((PrevRight + TailWidth) > (K.MaxRowWidth + FinishGrace))
                {
                    bTailExceedsFinishGrace = true;
                    break;
                }
                int32 NextExec = INDEX_NONE;
                int32 BestPin = TNumericLimits<int32>::Max();
                for (const int32 OutLink : Out[Cur])
                {
                    const FLink& Wire = P.Links[OutLink];
                    if (Wire.bExec && Wire.FromPin < BestPin)
                    {
                        BestPin = Wire.FromPin;
                        NextExec = Wire.To;
                    }
                }
                Cur = NextExec;
            }

            // If we haven't crossed MaxRowWidth yet, only break early at a quiet low-density boundary
            // when a long chain still lies ahead.
            if (CandidateRight <= K.MaxRowWidth)
            {
                if (!bTailExceedsFinishGrace || Row.Num() < 4 || EffectiveGrace <= 0.0f)
                {
                    return false;
                }
                const bool bQuietBoundary =
                    !IsTightlyCoupled(Row.Last(), BreakCandidate) &&
                    CountLocalPureInputs(BreakCandidate) <= 1;
                return bQuietBoundary;
            }

            // Past MaxRowWidth: let a finishing tail complete on the current row if it fits within FinishGrace.
            if (!bTailExceedsFinishGrace && (PrevRight + TailWidth) <= (K.MaxRowWidth + FinishGrace))
            {
                return false;
            }

            // Past MaxRowWidth with more work ahead: keep a tightly coupled burst together up to EffectiveGrace.
            if (EffectiveGrace > 0.0f &&
                CandidateRight <= (K.MaxRowWidth + EffectiveGrace) &&
                IsTightlyCoupled(Row.Last(), BreakCandidate))
            {
                return false;
            }

            return true;
        };
        while (Node != INDEX_NONE)
        {
            const FShape& Shape = P.Shapes[Node];
            if (ShouldBreakRow(Node, PrevRight + K.ExecGap + Shape.Width))
            {
                Break = FStart{Node, InLink, true};
                break;
            }
            float Top = -ExecLine(Shape);
            if (Row.Num() > 0 && InLink != INDEX_NONE)
            {
                const FLink& Incoming = P.Links[InLink];
                const FShape& Source = P.Shapes[Incoming.From];
                const float Output = Source.ExecOut.IsValidIndex(Incoming.FromPin) ? Source.ExecOut[Incoming.FromPin] : ExecLine(Source);
                Top += static_cast<float>(Part.At[Part.Nodes.Find(Incoming.From)].Y) + Output;
            }
            Done[Node] = true;
            Band = FMath::Max(Band, Top + Shape.Height);
            FPart Data;
            Feeds(Node, FVector2D::ZeroVector, Data);
            // Data of one column stays level with the pins it feeds; deeper data goes under the row.
            bool bOneColumn = true;
            float DataTop = TNumericLimits<float>::Max();
            for (int32 Index = 0; Index < Data.Nodes.Num(); ++Index)
            {
                bOneColumn &= FMath::IsNearlyEqual(static_cast<float>(Data.At[Index].X) + Width(Data.Nodes[Index]), -K.DataGap, 1.0f);
                DataTop = FMath::Min(DataTop, static_cast<float>(Top + Data.At[Index].Y));
            }
            // One column stays level with its pins, but never under the white wire: its top keeps LineClear below it.
            constexpr float LineClear = 16.0f;
            const float DataDown = Data.Nodes.Num() == 0 ? 0.0f
                                   : bOneColumn ? FMath::Max(0.0f, LineClear - DataTop)
                                                : FMath::Max(0.0f, Band + K.LaneGap - DataTop);
            // Right of the node before; its data clear of every box already in the row that it is level with.
            float X = Row.Num() == 0 ? 0.0f : PrevRight + K.ExecGap;
            for (int32 Index = 0; Index < Data.Nodes.Num(); ++Index)
            {
                const FBox2D Box = BoxAt(Data.Nodes[Index], FVector2D(Data.At[Index].X, Top + DataDown + Data.At[Index].Y));
                // Leave a vertical approach beside the reader, clear of the preceding
                // branch's alternate execution path and its nodes below the row.
                if (K.bRouteLongDataEdges && !Row.IsEmpty() &&
                    In[Data.Nodes[Index]].ContainsByPredicate([this](int32 Link)
                    {
                        const FLink& Feed = P.Links[Link];
                        return !Feed.bExec && !Feed.bDelegate && SharedPure[Feed.From];
                    }))
                {
                    const float BeforeApproach = X;
                    X = FMath::Max(X, static_cast<float>(PrevRight + K.DataGap + 64.0 - Box.Min.X));
                    SharedApproachWidth += X - BeforeApproach;
                }
                for (const FBox2D& Other : Local)
                {
                    if (Box.Min.Y < Other.Max.Y + K.InputGap && Other.Min.Y < Box.Max.Y + K.InputGap)
                    {
                        X = FMath::Max(X, static_cast<float>(Other.Max.X + K.DataGap - Box.Min.X));
                    }
                }
            }
            // Data computed from an exec node's output (loop Index, spawned Actor, ...), directly or transitively,
            // must follow that producer so it never lands to the left of the loop/exec node.
            // When an input comes from a deferred SharedPure node whose own upstream chain depends on an earlier
            // exec node in this row (e.g. For Loop.Index -> +1 -> Get Location -> Lerp/Distance -> AddBox, or
            // SetHealth -> - -> ToFloat -> / -> * -> Round -> Clamp -> Branch/ForLoop), reserve horizontal corridor
            // width for that shared pure subtree so it flows strictly left-to-right with 0 backward wires (cases 03 & 05).
            auto ComputeSharedPureWidth = [&](int32 RootShared, auto&& Self) -> float
            {
                TFunction<float(int32, TSet<int32>&)> Dfs = [&](int32 Cur, TSet<int32>& Visited) -> float
                {
                    if (Visited.Contains(Cur) || IsExecShape(P.Shapes[Cur]))
                    {
                        return 0.0f;
                    }
                    Visited.Add(Cur);
                    float MaxUp = 0.0f;
                    for (const int32 InEdge : In[Cur])
                    {
                        const FLink& L = P.Links[InEdge];
                        if (L.bExec || L.bDelegate || IsExecShape(P.Shapes[L.From]) || !IsFree(L.From))
                        {
                            continue;
                        }
                        MaxUp = FMath::Max(MaxUp, Dfs(L.From, Visited));
                    }
                    return Width(Cur) + (MaxUp > 0.0f ? (K.DataGap + MaxUp) : 0.0f);
                };
                TSet<int32> Visited;
                return Dfs(RootShared, Visited);
            };
            for (int32 DataIndex = 0; DataIndex < Data.Nodes.Num(); ++DataIndex)
            {
                const int32 DataNode = Data.Nodes[DataIndex];
                for (const int32 ExecProd : TransitiveExecProducers[DataNode])
                {
                    const int32 Producer = Part.Nodes.Find(ExecProd);
                    if (Producer != INDEX_NONE)
                    {
                        X = FMath::Max(X, static_cast<float>(Part.At[Producer].X + P.Shapes[ExecProd].Width +
                            K.DataGap - Data.At[DataIndex].X));
                    }
                }
                for (const int32 InEdge : In[DataNode])
                {
                    const FLink& Feed = P.Links[InEdge];
                    if (Feed.bExec || Feed.bDelegate || !SharedPure[Feed.From] || Done[Feed.From])
                    {
                        continue;
                    }
                    const float SubW = ComputeSharedPureWidth(Feed.From, ComputeSharedPureWidth);
                    for (const int32 ExecProd : TransitiveExecProducers[Feed.From])
                    {
                        const int32 Producer = Part.Nodes.Find(ExecProd);
                        if (Producer != INDEX_NONE)
                        {
                            X = FMath::Max(X, static_cast<float>(Part.At[Producer].X + P.Shapes[ExecProd].Width +
                                K.DataGap + SubW + K.DataGap - Data.At[DataIndex].X));
                        }
                    }
                }
            }
            // Also check direct SharedPure inputs wired into the current exec node itself.
            for (const int32 InEdge : In[Node])
            {
                const FLink& Feed = P.Links[InEdge];
                if (Feed.bExec || Feed.bDelegate || !SharedPure[Feed.From] || Done[Feed.From])
                {
                    continue;
                }
                const float SubW = ComputeSharedPureWidth(Feed.From, ComputeSharedPureWidth);
                for (const int32 ExecProd : TransitiveExecProducers[Feed.From])
                {
                    const int32 Producer = Part.Nodes.Find(ExecProd);
                    if (Producer != INDEX_NONE)
                    {
                        X = FMath::Max(X, static_cast<float>(Part.At[Producer].X + P.Shapes[ExecProd].Width +
                            K.DataGap + SubW + K.DataGap));
                    }
                }
            }
            // If any earlier exec node in this row forks to a downward branch (ExecOut > 1), keep this node's
            // exclusive pure inputs strictly to the right of that fork's right edge so the fork's downward
            // exec wire drops through a clean vertical corridor instead of slicing through our pure nodes.
            if (Data.Nodes.Num() > 0 && Row.Num() > 0)
            {
                for (int32 EarlierIdx = 0; EarlierIdx < Row.Num(); ++EarlierIdx)
                {
                    const int32 ForkNode = Row[EarlierIdx];
                    int32 WiredExecOut = 0;
                    for (const int32 LinkIdx : Out[ForkNode])
                    {
                        if (P.Links[LinkIdx].bExec)
                        {
                            ++WiredExecOut;
                        }
                    }
                    if (WiredExecOut > 1)
                    {
                        const int32 ForkAt = Part.Nodes.Find(ForkNode);
                        if (ForkAt != INDEX_NONE)
                        {
                            const float ForkClearX = static_cast<float>(Part.At[ForkAt].X) + P.Shapes[ForkNode].Width + K.ExecGap + 48.0f;
                            for (int32 DataIndex = 0; DataIndex < Data.Nodes.Num(); ++DataIndex)
                            {
                                X = FMath::Max(X, ForkClearX - static_cast<float>(Data.At[DataIndex].X));
                            }
                        }
                    }
                }
            }
            // Keep a row that begins at an entry/event from sending its pure data branches behind the entry's left edge.
            if (Row.Num() > 0 && P.Shapes[Start.Node].ExecIn < 0.0f)
            {
                for (int32 DataIndex = 0; DataIndex < Data.Nodes.Num(); ++DataIndex)
                {
                    X = FMath::Max(X, -static_cast<float>(Data.At[DataIndex].X));
                }
            }
            if (ShouldBreakRow(Node, X + Shape.Width))
            {
                Done[Node] = false;
                for (int32 Value : Data.Nodes)
                {
                    Done[Value] = false;
                }
                Break = FStart{Node, InLink, true};
                break;
            }
            Part.Add(Node, FVector2D(X, Top));
            Local.Add(BoxAt(Node, FVector2D(X, Top)));
            for (int32 Index = 0; Index < Data.Nodes.Num(); ++Index)
            {
                const FVector2D At(X + Data.At[Index].X, Top + DataDown + Data.At[Index].Y);
                Part.Add(Data.Nodes[Index], At);
                Local.Add(BoxAt(Data.Nodes[Index], At));
            }
            Row.Add(Node);
            PrevRight = X + Shape.Width;
            // The first exec output still to place goes on in this row; the others start rows of their own.
            // If an earlier exec output already goes to a fixed/done node (e.g. inserting a Branch whose True pin
            // continues into an existing fixed node while False goes to a new node), do not hijack False onto the
            // primary row: end this row here so MakeRoom shifts the fixed continuation right and False drops below.
            int32 Next = INDEX_NONE;
            int32 NextLink = INDEX_NONE;
            bool bPrimaryExecTaken = false;
            for (const int32 Link : Out[Node])
            {
                const FLink& Each = P.Links[Link];
                if (!Each.bExec || !IsExecShape(P.Shapes[Each.To]))
                {
                    continue;
                }
                if (Done[Each.To] || !IsFree(Each.To))
                {
                    if (Next == INDEX_NONE)
                    {
                        bPrimaryExecTaken = true;
                    }
                    continue;
                }
                // Defer acyclic diamond merges (e.g. CastA --Success--> DoOnce, CastA --Failed--> CastB --Success--> DoOnce)
                // until sibling branches are placed, so the merge node sits right of all predecessors without a backward loop.
                if (DeferredMergeNodes.Contains(Each.To))
                {
                    if (Next == INDEX_NONE)
                    {
                        bPrimaryExecTaken = true;
                    }
                    continue;
                }
                if (HasUnplacedAcyclicExecPredecessor(Each.To))
                {
                    DeferredMerges.Add(FStart{Each.To, Link, false, false});
                    DeferredMergeNodes.Add(Each.To);
                    if (Next == INDEX_NONE)
                    {
                        bPrimaryExecTaken = true;
                    }
                    continue;
                }
                if (Next == INDEX_NONE && !bPrimaryExecTaken)
                {
                    Next = Each.To;
                    NextLink = Link;
                }
                else
                {
                    Branches.Add(FStart{Each.To, Link, false, true});
                }
            }
            Node = Next;
            InLink = NextLink;
        }
        Branches.RemoveAll([&Row](const FStart& Each) { return Row.Contains(Each.Node); });

        FVector2D Want(P.Origin.X, NextRootY);
        if (Start.Link == INDEX_NONE)
        {
            // Delegate callback affinity (EW-005): place a floating CustomEvent near its BindEvent partner
            // (and balanced against any fixed downstream exec merge target) instead of dumping it at Origin.
            int32 BindPartner = INDEX_NONE;
            for (const int32 Link : Out[Start.Node])
            {
                const FLink& Each = P.Links[Link];
                if (Each.bDelegate && IsPlaced(Each.To))
                {
                    BindPartner = Each.To;
                    break;
                }
            }
            if (BindPartner == INDEX_NONE)
            {
                for (const int32 Link : In[Start.Node])
                {
                    const FLink& Each = P.Links[Link];
                    if (Each.bDelegate && IsPlaced(Each.From))
                    {
                        BindPartner = Each.From;
                        break;
                    }
                }
            }
            if (BindPartner != INDEX_NONE)
            {
                double AnchorX = Pos[BindPartner].X;
                double AnchorY = Pos[BindPartner].Y + P.Shapes[BindPartner].Height + K.RegionGap;
                // If this callback row directly feeds an already-placed merge node, keep its right edge
                // strictly left of that merge target so the merge wire stays forward (never overshoots into a U-turn).
                if (Row.Num() > 0)
                {
                    for (const int32 Link : Out[Row.Last()])
                    {
                        const FLink& Each = P.Links[Link];
                        if (Each.bExec && IsPlaced(Each.To) && !Part.Nodes.Contains(Each.To))
                        {
                            const FBox2D PartBounds = Bounds(P, Part);
                            const double ChainLeftOffset = PartBounds.bIsValid ? FMath::Min(0.0, PartBounds.Min.X) : 0.0;
                            const double MinWantX = P.Origin.X - ChainLeftOffset;
                            const double IdealLeftOfTarget = Pos[Each.To].X - PartBounds.Max.X - K.ExecGap;
                            AnchorX = FMath::Max(MinWantX, FMath::Min(AnchorX, IdealLeftOfTarget));
                            break;
                        }
                    }
                }
                Want = FVector2D(AnchorX, AnchorY);
            }
            else if (Row.Num() > 0)
            {
                // Stage 2.1 (EW-002 / EW-005): if a secondary entry chain flows into an already-placed
                // shared merge node M, align it immediately left of M on the first free row below M
                // (clamped to LeftX = P.Origin.X). Fall back to flush-left if pushed > 2 row heights below M.
                int32 MergeTarget = INDEX_NONE;
                for (const int32 Link : Out[Row.Last()])
                {
                    const FLink& Each = P.Links[Link];
                    if (Each.bExec && IsPlaced(Each.To) && !Part.Nodes.Contains(Each.To))
                    {
                        MergeTarget = Each.To;
                        break;
                    }
                }
                if (MergeTarget != INDEX_NONE)
                {
                    const FBox2D PartBounds = Bounds(P, Part);
                    const double ChainRight = PartBounds.bIsValid ? PartBounds.Max.X : static_cast<double>(PrevRight);
                    const double ChainLeftOffset = PartBounds.bIsValid ? FMath::Min(0.0, PartBounds.Min.X) : 0.0;
                    const double MinWantX = P.Origin.X - ChainLeftOffset;
                    const double TargetX = FMath::Max(MinWantX, Pos[MergeTarget].X - K.ExecGap - ChainRight);
                    const double TargetY = Pos[MergeTarget].Y + P.Shapes[MergeTarget].Height + K.RowGap -
                                           (PartBounds.bIsValid ? PartBounds.Min.Y : 0.0);
                    FVector2D Candidate(TargetX, TargetY);
                    const int32 InRegion = Region[Start.Node];
                    for (int32 Step = 0; Step < 400; ++Step)
                    {
                        const float Down = NeedDown(Part, Candidate, InRegion, TNumericLimits<float>::Max());
                        if (Down <= 0.0f)
                        {
                            break;
                        }
                        Candidate.Y += Down;
                    }
                    const double RowHeight = FMath::Max(static_cast<double>(P.Shapes[MergeTarget].Height),
                                                        PartBounds.bIsValid ? PartBounds.GetSize().Y : 120.0) + K.RowGap;
                    if (Candidate.Y <= Pos[MergeTarget].Y + 2.0 * RowHeight)
                    {
                        Want = Candidate;
                    }
                }
            }
        }
        else if (Start.Link != INDEX_NONE)
        {
            const FLink& From = P.Links[Start.Link];
            const FShape& Source = P.Shapes[From.From];
            const float Line = Pos[From.From].Y + (Source.ExecOut.IsValidIndex(From.FromPin) ? Source.ExecOut[From.FromPin] : ExecLine(Source));
            const float* Left = Start.bBreak ? RowLeftOfBreak.Find(Start.Link) : nullptr;
            Want = Left ? FVector2D(*Left, Line) : FVector2D(Pos[From.From].X + Source.Width + K.ExecGap, Line);
            // If an earlier exec output of From.From is a deferred merge (not yet placed on the primary line),
            // drop this secondary branch below From.From so the primary exec wire has a clear horizontal corridor.
            if (Start.bSide && !Start.bBreak)
            {
                bool bHasEarlierDeferredMerge = false;
                for (const int32 OutLink : Out[From.From])
                {
                    const FLink& Sibling = P.Links[OutLink];
                    if (Sibling.bExec && Sibling.FromPin < From.FromPin && DeferredMergeNodes.Contains(Sibling.To))
                    {
                        bHasEarlierDeferredMerge = true;
                        break;
                    }
                }
                // A long primary wire can span an empty slot before its target.
                // Keep a side branch out of that slot when it covers the wire.
                if (!bHasEarlierDeferredMerge && K.bRouteLongDataEdges)
                {
                    for (int32 OutLink : Out[From.From])
                    {
                        const FLink& Main = P.Links[OutLink];
                        if (!Main.bExec || Main.FromPin >= From.FromPin || !IsPlaced(Main.To) ||
                            !Source.ExecOut.IsValidIndex(Main.FromPin)) { continue; }
                        const double MainY = Pos[From.From].Y + Source.ExecOut[Main.FromPin];
                        if (FMath::Abs(MainY - Pos[Main.To].Y - ExecLine(P.Shapes[Main.To])) > 1.0) { continue; }
                        for (int32 I = 0; I < Part.Nodes.Num(); ++I)
                        {
                            const FBox2D Box = BoxAt(Part.Nodes[I], Want + Part.At[I]);
                            if (Box.Min.X < Pos[Main.To].X && Box.Min.Y <= MainY && Box.Max.Y >= MainY)
                            {
                                Want.Y += MainY + K.NodePad - Box.Min.Y;
                            }
                        }
                    }
                }
                if (bHasEarlierDeferredMerge)
                {
                    const FBox2D PartBounds = Bounds(P, Part);
                    const double LocalTop = PartBounds.bIsValid ? PartBounds.Min.Y : -static_cast<double>(ExecLine(P.Shapes[Start.Node]));
                    Want.Y = FMath::Max(Want.Y, Pos[From.From].Y + Source.Height + K.RowGap - LocalTop);
                }
            }
        }
        // A source in a fixed node or an earlier branch is not in this row's local Part. Constrain
        // against its world position too. An explicit row break is allowed to wrap back to the left.
        if (!Start.bBreak)
        {
            auto ComputeSharedPureWidthWorld = [&](int32 RootShared) -> float
            {
                TFunction<float(int32, TSet<int32>&)> Dfs = [&](int32 Cur, TSet<int32>& Visited) -> float
                {
                    if (Visited.Contains(Cur) || IsExecShape(P.Shapes[Cur]))
                    {
                        return 0.0f;
                    }
                    Visited.Add(Cur);
                    float MaxUp = 0.0f;
                    for (const int32 InEdge : In[Cur])
                    {
                        const FLink& L = P.Links[InEdge];
                        if (L.bExec || L.bDelegate || IsExecShape(P.Shapes[L.From]) || !IsFree(L.From))
                        {
                            continue;
                        }
                        MaxUp = FMath::Max(MaxUp, Dfs(L.From, Visited));
                    }
                    return Width(Cur) + (MaxUp > 0.0f ? (K.DataGap + MaxUp) : 0.0f);
                };
                TSet<int32> Visited;
                return Dfs(RootShared, Visited);
            };
            for (int32 PartIndex = 0; PartIndex < Part.Nodes.Num(); ++PartIndex)
            {
                const int32 DataNode = Part.Nodes[PartIndex];
                for (const int32 Link : In[DataNode])
                {
                    const FLink& Incoming = P.Links[Link];
                    if (Incoming.bExec || Incoming.bDelegate) { continue; }
                    if (!IsExecShape(P.Shapes[DataNode]) && Done[Incoming.From] && !Part.Nodes.Contains(Incoming.From) &&
                        IsExecShape(P.Shapes[Incoming.From]))
                    {
                        Want.X = FMath::Max(Want.X, Pos[Incoming.From].X + P.Shapes[Incoming.From].Width +
                            K.DataGap - Part.At[PartIndex].X);
                    }
                    else if (SharedPure[Incoming.From] && !Done[Incoming.From])
                    {
                        const float SubW = ComputeSharedPureWidthWorld(Incoming.From);
                        for (const int32 ExecProd : TransitiveExecProducers[Incoming.From])
                        {
                            if (IsPlaced(ExecProd) && !Part.Nodes.Contains(ExecProd))
                            {
                                Want.X = FMath::Max(Want.X, Pos[ExecProd].X + P.Shapes[ExecProd].Width +
                                    K.DataGap + SubW + K.DataGap - Part.At[PartIndex].X);
                            }
                        }
                    }
                }
            }
            // Any non-break row (including a side branch merging into a shared downstream node like case 02-6)
            // must sit to the right of all already-placed in-region exec predecessors so every merging branch
            // flows forward without leftward diagonal backtracking.
            if (Start.Link != INDEX_NONE)
            {
                const int32 UpstreamNode = P.Links[Start.Link].From;
                TArray<int32> ExecPreds;
                ExecPreds.Add(UpstreamNode);
                for (const int32 PredLink : In[Start.Node])
                {
                    const FLink& PredWire = P.Links[PredLink];
                    if (PredWire.bExec && IsPlaced(PredWire.From) && !Part.Nodes.Contains(PredWire.From) &&
                        Region[PredWire.From] == Region[Start.Node])
                    {
                        ExecPreds.AddUnique(PredWire.From);
                        Want.X = FMath::Max(Want.X, Pos[PredWire.From].X + Width(PredWire.From) + K.ExecGap);
                    }
                }
                const float ClearY = FMath::Max(K.NodePad, K.InputGap) + 1.0f;
                for (const int32 PredNode : ExecPreds)
                {
                    const FBox2D UpstreamBox = BoxAt(PredNode, Pos[PredNode]);
                    for (int32 PartIndex = 0; PartIndex < Part.Nodes.Num(); ++PartIndex)
                    {
                        const int32 PartNode = Part.Nodes[PartIndex];
                        if (IsExecShape(P.Shapes[PartNode]))
                        {
                            continue;
                        }
                        const double DataMinY = Want.Y + Part.At[PartIndex].Y;
                        const double DataMaxY = DataMinY + P.Shapes[PartNode].Height;
                        if (DataMinY < UpstreamBox.Max.Y + ClearY && UpstreamBox.Min.Y < DataMaxY + ClearY)
                        {
                            Want.X = FMath::Max(Want.X, static_cast<float>(UpstreamBox.Max.X + K.DataGap - Part.At[PartIndex].X));
                        }
                    }
                }
                if (P.Shapes[UpstreamNode].ExecIn < 0.0f)
                {
                    const FBox2D PartBounds = Bounds(P, Part);
                    if (PartBounds.bIsValid)
                    {
                        Want.X = FMath::Max(Want.X, static_cast<float>(Pos[UpstreamNode].X) - static_cast<float>(PartBounds.Min.X));
                    }
                }
            }
            // For a secondary branch (e.g. Sequence Then 1 / Then 2) carrying its own multi-stage exclusive
            // pure calculation chain (PartBounds.Min.X < -260), shift the branch row right so its exclusive
            // calculation chain stays cleanly inside this swimlane right of the parent fork (e.g. Sequence)
            // instead of spilling left into the shared pure cluster.
            if (Start.bSide && Start.Link != INDEX_NONE)
            {
                const int32 ForkNode = P.Links[Start.Link].From;
                const FBox2D PartBounds = Bounds(P, Part);
                if (PartBounds.bIsValid && PartBounds.Min.X < -260.0)
                {
                    const double DesiredLeft = Pos[ForkNode].X + K.DataGap;
                    Want.X = FMath::Max(Want.X, DesiredLeft - PartBounds.Min.X);
                }
            }
        }
        // A function result reached from a loop's Completed (or a multi-entry shared return) belongs
        // after the already placed execution body. Single-entry early-exit ReturnNodes stay close to
        // their owning Branch/IsValid instead of being flung to the bottom-right corner (cases 02-6/7/8).
        const FShape& FirstShape = P.Shapes[Start.Node];
        if (Start.bSide && FirstShape.ExecIn >= 0.0f && FirstShape.ExecOut.Num() == 0 &&
            ShouldDeferTerminalToFarCorner(Start.Node))
        {
            TerminalRows.Add(Start.Node);
            for (int32 PlacedNode = 0; PlacedNode < Count; ++PlacedNode)
            {
                if (Done[PlacedNode] && !Part.Nodes.Contains(PlacedNode) && Region[PlacedNode] == Region[Start.Node])
                {
                    Want.X = FMath::Max(Want.X, Pos[PlacedNode].X + P.Shapes[PlacedNode].Width + K.ExecGap);
                    Want.Y = FMath::Max(Want.Y, Pos[PlacedNode].Y + P.Shapes[PlacedNode].Height + K.RowGap + FirstShape.ExecIn);
                }
            }
        }
        // Also track a shared Return node (ExecOut == 0 with >= 2 incoming exec links) reached inline along a row
        // so the post-pass in Solve() settles it cleanly below all body rows even under right-to-left branch DFS.
        if (Row.Num() > 0)
        {
            const int32 TailNode = Row.Last();
            if (P.Shapes[TailNode].ExecIn >= 0.0f && P.Shapes[TailNode].ExecOut.Num() == 0)
            {
                int32 ExecInCount = 0;
                for (const int32 Link : In[TailNode])
                {
                    if (P.Links[Link].bExec) { ++ExecInCount; }
                }
                if (ExecInCount >= 2)
                {
                    TerminalRows.Add(TailNode);
                }
            }
        }
        const bool bInsert = MakeRoom(Start, Part, Row, Want);
        const bool bKeepLine = Start.Link != INDEX_NONE && !Start.bSide && !Start.bBreak;
        float PushLine = NoLine;
        if (bKeepLine)
        {
            PushLine = static_cast<float>(Want.Y);
        }
        else if (Start.Link != INDEX_NONE)
        {
            const int32 FromNode = P.Links[Start.Link].From;
            PushLine = static_cast<float>(Pos[FromNode].Y + ExecLine(P.Shapes[FromNode]));
        }
        const FVector2D At = PlaceBlock(Part, Want, !bInsert && bKeepLine, PushLine, !bKeepLine && Start.Link != INDEX_NONE);
        if (Start.Link == INDEX_NONE)
        {
            NextRootY = FMath::Max(NextRootY, static_cast<float>(Bounds(P, Part).Max.Y + At.Y + K.RowGap));
        }
        if (Start.bBreak)
        {
            AddBreak(Start, Row);
        }
        if (Break.Node != INDEX_NONE)
        {
            RowOfBreak.Add(Break.Link, Part.Nodes);
            RowLeftOfBreak.Add(Break.Link, Pos[Row[0]].X);
            Branches.Insert(Break, 0);
        }
        // Order secondary branches from right-to-left along the current row (preserving pin order on the same
        // node) so inner sub-branches of an earlier fork (e.g. Branch0.False inside Sequence.Then0) finish
        // inside their own swimlane BEFORE outer sibling branches (Sequence.Then1 / Then2) start — 0 white crossings!
        if (Branches.Num() > 1)
        {
            Branches.StableSort([this](const FStart& A, const FStart& B)
            {
                if (A.bBreak != B.bBreak)
                {
                    return A.bBreak;
                }
                if (A.Link != INDEX_NONE && B.Link != INDEX_NONE)
                {
                    const int32 FromA = P.Links[A.Link].From;
                    const int32 FromB = P.Links[B.Link].From;
                    if (FromA != FromB)
                    {
                        return Pos[FromA].X > Pos[FromB].X;
                    }
                    return P.Links[A.Link].FromPin < P.Links[B.Link].FromPin;
                }
                return false;
            });
        }
        Queue.Insert(Branches, 0);
    }

    // The two reroutes of a break: right of the row it leaves, then left of the row it enters, both in the gap between.
    void AddBreak(const FStart& Start, const TArray<int32>& Row)
    {
        const TArray<int32>* Above = RowOfBreak.Find(Start.Link);
        if (!Above || Row.Num() == 0)
        {
            return;
        }
        float Bottom = -TNumericLimits<float>::Max();
        for (const int32 Node : *Above)
        {
            Bottom = FMath::Max(Bottom, static_cast<float>(Pos[Node].Y + P.Shapes[Node].Height));
        }
        float Top = TNumericLimits<float>::Max();
        for (const int32 Node : Row)
        {
            Top = FMath::Min(Top, static_cast<float>(Pos[Node].Y));
        }
        const FLink& Wire = P.Links[Start.Link];
        FRowBreak Each;
        Each.Link = Start.Link;
        const float Mid = Top > Bottom ? (Bottom + Top) * 0.5f : Top - K.NodePad;
        Each.A = FVector2D(Pos[Wire.From].X + P.Shapes[Wire.From].Width + K.DataGap, Mid);
        Each.B = FVector2D(Pos[Start.Node].X - K.DataGap, Mid);
        Breaks.Add(Each);
    }

    // Places shared pure nodes (consumed by multiple distinct exec nodes) in consumers-before-producers order
    // at their consumers' left-bus X and median Y, pulling any private pure inputs along with them.
    void PlaceSharedPureNodes()
    {
        TArray<int32> Pending;
        TSet<int32> PendingSet;
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (SharedPure[Node] && !Done[Node] && IsFree(Node))
            {
                Pending.Add(Node);
                PendingSet.Add(Node);
            }
        }
        if (Pending.Num() == 0)
        {
            return;
        }
        TMap<int32, int32> OutPendingDeg;
        for (const int32 Node : Pending)
        {
            int32 Deg = 0;
            for (const int32 Link : Out[Node])
            {
                const FLink& Each = P.Links[Link];
                if (!Each.bExec && !Each.bDelegate && PendingSet.Contains(Each.To))
                {
                    ++Deg;
                }
            }
            OutPendingDeg.Add(Node, Deg);
        }
        TArray<int32> Order;
        Order.Reserve(Pending.Num());
        TArray<int32> Ready;
        for (const int32 Node : Pending)
        {
            if (OutPendingDeg[Node] == 0)
            {
                Ready.Add(Node);
            }
        }
        while (Ready.Num() > 0)
        {
            const int32 Node = Ready.Pop(EAllowShrinking::No);
            Order.Add(Node);
            for (const int32 Link : In[Node])
            {
                const FLink& Each = P.Links[Link];
                if (!Each.bExec && !Each.bDelegate && PendingSet.Contains(Each.From))
                {
                    int32& Deg = OutPendingDeg[Each.From];
                    if (--Deg == 0)
                    {
                        Ready.Add(Each.From);
                    }
                }
            }
        }
        for (const int32 Node : Pending)
        {
            if (!Order.Contains(Node))
            {
                Order.Add(Node);
            }
        }

        for (const int32 Node : Order)
        {
            if (Done[Node])
            {
                continue;
            }
            double MinConsumerX = TNumericLimits<double>::Max();
            TArray<double> TargetYs;
            TArray<TPair<double, double>> ConsumerXY;
            for (const int32 Link : Out[Node])
            {
                const FLink& Each = P.Links[Link];
                if (Each.bExec || Each.bDelegate || Each.To == Node || !IsPlaced(Each.To))
                {
                    continue;
                }
                const FShape& Reader = P.Shapes[Each.To];
                if (!Reader.DataIn.IsValidIndex(Each.ToPin) || !P.Shapes[Node].DataOut.IsValidIndex(Each.FromPin))
                {
                    continue;
                }
                MinConsumerX = FMath::Min(MinConsumerX, Pos[Each.To].X);
                const double TY = Pos[Each.To].Y + Reader.DataIn[Each.ToPin] - P.Shapes[Node].DataOut[Each.FromPin];
                TargetYs.Add(TY);
                ConsumerXY.Add(TPair<double, double>(Pos[Each.To].X, TY));
            }
            if (TargetYs.Num() == 0)
            {
                continue;
            }
            TargetYs.Sort();
            const int32 Mid = TargetYs.Num() / 2;
            double MedianY = (TargetYs.Num() % 2 == 0)
                ? (TargetYs[Mid - 1] + TargetYs[Mid]) * 0.5
                : TargetYs[Mid];
            // If this shared pure feeds both a near consumer (at MinConsumerX) and a farther consumer whose
            // target pin sits at the very top (e.g. BasePos -> MakeArray[0] bypassing BasePos -> + / -),
            // align with that topmost far pin so the bypass wire runs straight horizontally above the near nodes.
            for (const TPair<double, double>& CXY : ConsumerXY)
            {
                if (CXY.Key > MinConsumerX + 120.0 && CXY.Value <= TargetYs[0] + 1.0)
                {
                    MedianY = CXY.Value;
                    break;
                }
            }
            double WantX = MinConsumerX - K.DataGap - Width(Node);
            FPart Part;
            Done[Node] = true;
            Part.Add(Node, FVector2D::ZeroVector);
            Feeds(Node, FVector2D::ZeroVector, Part);
            // Constrain EVERY node in the expanded pure subtree (not just the root shared node) to sit
            // to the right of any placed exec producer it depends on (fixes cases 03 & 05 leftward backtracking).
            for (int32 PartIdx = 0; PartIdx < Part.Nodes.Num(); ++PartIdx)
            {
                const int32 PartNode = Part.Nodes[PartIdx];
                for (const int32 ExecProd : TransitiveExecProducers[PartNode])
                {
                    if (IsPlaced(ExecProd))
                    {
                        WantX = FMath::Max(WantX, Pos[ExecProd].X + P.Shapes[ExecProd].Width + K.DataGap - Part.At[PartIdx].X);
                    }
                }
                for (const int32 InLink : In[PartNode])
                {
                    const FLink& Incoming = P.Links[InLink];
                    if (!Incoming.bExec && !Incoming.bDelegate && IsPlaced(Incoming.From) &&
                        !Part.Nodes.Contains(Incoming.From) && IsExecShape(P.Shapes[Incoming.From]))
                    {
                        WantX = FMath::Max(WantX, Pos[Incoming.From].X + P.Shapes[Incoming.From].Width + K.DataGap - Part.At[PartIdx].X);
                    }
                }
            }
            double WantY = MedianY;
            // Detect single-band / single-branch exclusive shared pure nodes (e.g., `Length` read only by
            // the `then` branch in case 05): allow cohesive downward push so they stay under their own
            // branch instead of sinking below a sibling `else` branch and wiring upward across it.
            double MinConsTop = TNumericLimits<double>::Max();
            double MaxConsTop = -TNumericLimits<double>::Max();
            double MaxConsBottom = -TNumericLimits<double>::Max();
            for (const int32 Link : Out[Node])
            {
                const FLink& Each = P.Links[Link];
                if (Each.bExec || Each.bDelegate || Each.To == Node || !IsPlaced(Each.To)) { continue; }
                MinConsTop = FMath::Min(MinConsTop, Pos[Each.To].Y);
                MaxConsTop = FMath::Max(MaxConsTop, Pos[Each.To].Y);
                MaxConsBottom = FMath::Max(MaxConsBottom, Pos[Each.To].Y + P.Shapes[Each.To].Height);
            }
            const bool bSingleBandShared = (MinConsTop < MaxConsTop + 1.0) && ((MaxConsTop - MinConsTop) <= 180.0);
            float SharedPushLine = NoLine;
            if (bSingleBandShared && K.bAllowMovingExisting)
            {
                SharedPushLine = static_cast<float>(MinConsTop);
                WantY = FMath::Max(WantY, MaxConsBottom + K.LaneGap);
            }
            // Wide fan-outs get a common horizontal lane below their readers. Keep
            // independent event rows separate and leave short local expressions alone.
            if (K.bRouteLongDataEdges && ConsumerXY.Num() >= 3)
            {
                double Right = MinConsumerX;
                double Bottom = MedianY;
                for (const auto& Reader : ConsumerXY) { Right = FMath::Max(Right, Reader.Key); }
                if (Right - MinConsumerX > 900.0)
                {
                    for (int32 I = 0; I < Count; ++I)
                    {
                        if (I != Node && IsPlaced(I) && Region[I] == Region[Node] &&
                            Pos[I].X + Width(I) >= MinConsumerX && Pos[I].X <= Right)
                        {
                            Bottom = FMath::Max(Bottom, Pos[I].Y + P.Shapes[I].Height);
                        }
                    }
                    // Align sibling expressions sharing a producer on the left of
                    // their earliest common reader. Respect execution dependencies.
                    if (TransitiveExecProducers[Node].IsEmpty())
                    {
                        for (int32 Input : In[Node])
                        {
                            const int32 Source = P.Links[Input].From;
                            if (!SharedPure[Source]) { continue; }
                            for (int32 Output : Out[Source])
                            {
                                const int32 Peer = P.Links[Output].To;
                                if (!SharedPure[Peer] || Region[Peer] != Region[Node]) { continue; }
                                for (int32 Edge : Out[Peer])
                                {
                                    const FLink& Read = P.Links[Edge];
                                    if (!Read.bExec && !Read.bDelegate && IsPlaced(Read.To))
                                    {
                                        WantX = FMath::Min(WantX, Pos[Read.To].X - K.DataGap - Width(Node));
                                    }
                                }
                            }
                        }
                    }
                    WantY = Bottom + K.NodePad;
                }
            }
            for (int32 Pass = 0; Pass < 8 && Breaks.Num() > 0; ++Pass)
            {
                bool bHitBreak = false;
                for (int32 PartIdx = 0; PartIdx < Part.Nodes.Num(); ++PartIdx)
                {
                    const FBox2D PartBox = BoxAt(Part.Nodes[PartIdx], FVector2D(WantX, WantY) + Part.At[PartIdx]);
                    for (const FRowBreak& Br : Breaks)
                    {
                        for (const FVector2D& Pt : {Br.A, Br.B})
                        {
                            const FBox2D KnotBox(Pt - FVector2D(20.0, 16.0), Pt + FVector2D(20.0, 16.0));
                            if (Cross(PartBox, KnotBox))
                            {
                                WantY = FMath::Max(WantY, KnotBox.Max.Y + 8.0 - Part.At[PartIdx].Y);
                                bHitBreak = true;
                            }
                        }
                    }
                }
                if (!bHitBreak) { break; }
            }
            PlaceBlock(Part, FVector2D(WantX, WantY), false, SharedPushLine, bSingleBandShared && K.bAllowMovingExisting);
        }
    }

    // A pure node no free node reads: its tree beside the placed node that reads it, else at the origin.
    void PlaceValue(int32 Node)
    {
        FPart Part;
        Done[Node] = true;
        Part.Add(Node, FVector2D::ZeroVector);
        Feeds(Node, FVector2D::ZeroVector, Part);
        FVector2D Want(P.Origin.X, NextRootY);
        bool bBeside = false;
        float Line = NoLine;
        for (const int32 Link : Out[Node])
        {
            const FLink& Each = P.Links[Link];
            const FShape& Reader = P.Shapes[Each.To];
            if (!Each.bExec && Each.To != Node && Done[Each.To] && !Part.Nodes.Contains(Each.To) && Reader.DataIn.IsValidIndex(Each.ToPin) &&
                P.Shapes[Node].DataOut.IsValidIndex(Each.FromPin))
            {
                Want = FVector2D(Pos[Each.To].X - K.DataGap - Width(Node), Pos[Each.To].Y + Reader.DataIn[Each.ToPin] - P.Shapes[Node].DataOut[Each.FromPin]);
                bBeside = true;
                Line = static_cast<float>(Pos[Each.To].Y);
                break;
            }
        }

        // When placing a pure input tree beside a fixed reader (case 03), if Want collides with an existing
        // node/obstacle, search nearby collision-free slots left/above/below the reader before falling back
        // to PlaceBlock's unbounded downward NeedDown loop (which can drop pure inputs 2000+ units to the bottom).
        if (bBeside)
        {
            const int32 InRegion = Region[Part.Nodes[0]];
            // A region's bounding rectangle includes empty space between unrelated
            // comment boxes. Check the actual locked obstacles for a local input tree.
            TArray<McpWireGeometry::FWire> FixedExecWires;
            if (!K.bAllowMovingExisting)
            {
                for (const FLink& Edge : P.Links)
                {
                    if (!Edge.bExec || IsFree(Edge.From) || IsFree(Edge.To)) { continue; }
                    const FShape& Source = P.Shapes[Edge.From];
                    if (!Source.ExecOut.IsValidIndex(Edge.FromPin)) { continue; }
                    FixedExecWires.Emplace(Pos[Edge.From] + FVector2D(Source.Width, Source.ExecOut[Edge.FromPin]),
                                           Pos[Edge.To] + FVector2D(0, ExecLine(P.Shapes[Edge.To])));
                }
            }
            const auto Fits = [&](const FVector2D& At)
            {
                for (int32 I = 0; I < Part.Nodes.Num(); ++I)
                {
                    const FBox2D Box = BoxAt(Part.Nodes[I], At + Part.At[I]).ExpandBy(K.NodePad);
                    for (const McpWireGeometry::FWire& Wire : FixedExecWires)
                    {
                        if (Wire.Crosses(Box)) { return false; }
                    }
                    for (const FBox2D& Fixed : PlacedBox)
                    {
                        if (Cross(Box, Fixed)) { return false; }
                    }
                    for (const FBox2D& Obstacle : ObstacleAt)
                    {
                        if (Obstacle.bIsValid && Cross(Box, Obstacle)) { return false; }
                    }
                }
                return true;
            };
            {
                const double ColStep = FMath::Max(48.0, static_cast<double>(K.DataGap));
                const double YStep = 32.0;
                bool bFoundLocal = false;
                double BestCost = TNumericLimits<double>::Max();
                FVector2D BestAt = Want;
                for (int32 Col = 0; Col <= 32; ++Col)
                {
                    if (Col * ColStep >= BestCost) { break; }
                    const double CandX = Want.X - Col * ColStep;
                    for (int32 RowStep = 0; RowStep <= 12; ++RowStep)
                    {
                        const int32 Signs[2] = {1, -1};
                        const int32 SignCount = (RowStep == 0) ? 1 : 2;
                        for (int32 S = 0; S < SignCount; ++S)
                        {
                            const double DeltaY = Signs[S] * RowStep * YStep;
                            if (FMath::Abs(DeltaY) > 420.0)
                            {
                                continue;
                            }
                            const FVector2D Cand(CandX, Want.Y + DeltaY);
                            if (Fits(Cand))
                            {
                                // Prefer staying close to Want; slight preference for below over above, and closer columns.
                                const double UpPenalty = (DeltaY < 0.0) ? 32.0 : 0.0;
                                const double Cost = FMath::Abs(Cand.X - Want.X) + 2.25 * FMath::Abs(DeltaY) + UpPenalty;
                                if (Cost < BestCost)
                                {
                                    BestCost = Cost;
                                    BestAt = Cand;
                                    bFoundLocal = true;
                                }
                            }
                        }
                    }
                }
                if (bFoundLocal)
                {
                    for (int32 Index = 0; Index < Part.Nodes.Num(); ++Index)
                    {
                        const int32 PartNode = Part.Nodes[Index];
                        Pos[PartNode] = BestAt + Part.At[Index];
                        AddPlaced(BoxAt(PartNode, Pos[PartNode]), InRegion);
                    }
                    return;
                }
            }
        }

        // When local search failed beside a fixed reader (e.g., an 8-node pure subtree beside Spawn System Attached
        // inside a comment box), use cohesive push so lower unrelated comment boxes/events shift down as rigid
        // bodies instead of dropping the new pure tree to the very bottom of the graph.
        const FVector2D At = PlaceBlock(Part, Want, false, Line, bBeside && K.bAllowMovingExisting);
        if (!bBeside)
        {
            NextRootY = FMath::Max(NextRootY, static_cast<float>(Bounds(P, Part).Max.Y + At.Y + K.RowGap));
        }
    }

    // Route leftward / looping exec wires (e.g. Delay re-fire back to an earlier Branch) through a clear
    // outer horizontal corridor below all intervening nodes (including pure data sub-rows) and comment obstacles,
    // staggering parallel return lanes in the same region from right to left by +32 (EW-002).
    void RouteBackwardExecEdges()
    {
        TSet<int32> AlreadyRouted;
        for (const FRowBreak& Existing : Breaks)
        {
            AlreadyRouted.Add(Existing.Link);
        }
        TArray<FBox2D> KnotBoxes;
        for (const FRowBreak& Existing : Breaks)
        {
            for (const FVector2D& Pt : {Existing.A, Existing.B})
            {
                const FVector2D At(FMath::RoundToInt(Pt.X - 16.0), FMath::RoundToInt(Pt.Y - 12.0));
                KnotBoxes.Emplace(At, At + FVector2D(32.0, 24.0));
            }
        }
        auto IsKnotPointFree = [&](const FVector2D& Centre) -> bool
        {
            const FVector2D At(FMath::RoundToInt(Centre.X - 16.0), FMath::RoundToInt(Centre.Y - 12.0));
            const FBox2D Candidate(At - FVector2D(4.0, 4.0), At + FVector2D(36.0, 28.0));
            for (int32 Node = 0; Node < Count; ++Node)
            {
                if (IsPlaced(Node) && Cross(Candidate, BoxAt(Node, Pos[Node])))
                {
                    return false;
                }
            }
            for (const FBox2D& Obstacle : ObstacleAt)
            {
                if (Obstacle.bIsValid && Cross(Candidate, Obstacle))
                {
                    return false;
                }
            }
            for (const FBox2D& ExistingKnot : KnotBoxes)
            {
                if (Cross(Candidate, ExistingKnot))
                {
                    return false;
                }
            }
            return true;
        };

        TArray<int32> Candidates;
        for (int32 Link = 0; Link < P.Links.Num(); ++Link)
        {
            const FLink& Each = P.Links[Link];
            if (!Each.bExec || AlreadyRouted.Contains(Link) || !IsPlaced(Each.From) || !IsPlaced(Each.To))
            {
                continue;
            }
            if (!IsFree(Each.From) && !IsFree(Each.To))
            {
                continue;
            }
            const double FromRight = Pos[Each.From].X + P.Shapes[Each.From].Width;
            const double ToLeft = Pos[Each.To].X;
            if (ToLeft >= FromRight - 16.0)
            {
                continue;
            }
            Candidates.Add(Link);
        }
        // Order per region by source X right-to-left so multiple back-edges stagger cleanly without crossing.
        Candidates.Sort([this](int32 A, int32 B)
        {
            const FLink& LA = P.Links[A];
            const FLink& LB = P.Links[B];
            if (Region[LA.From] != Region[LB.From])
            {
                return Region[LA.From] < Region[LB.From];
            }
            const double RightA = Pos[LA.From].X + P.Shapes[LA.From].Width;
            const double RightB = Pos[LB.From].X + P.Shapes[LB.From].Width;
            if (!FMath::IsNearlyEqual(RightA, RightB, 0.5))
            {
                return RightA > RightB;
            }
            return A < B;
        });

        TMap<int32, int32> RegionStagger;
        for (const int32 Link : Candidates)
        {
            const FLink& Each = P.Links[Link];
            const FShape& FromShape = P.Shapes[Each.From];
            const FShape& ToShape = P.Shapes[Each.To];
            const double FromRight = Pos[Each.From].X + FromShape.Width;
            const double ToLeft = Pos[Each.To].X;
            const double HorizontalBackSpan = FromRight - ToLeft;
            const double ExitX = FromRight + FMath::Max(32.0f, K.DataGap * 0.75f);
            const double EnterX = ToLeft - FMath::Max(32.0f, K.DataGap * 0.75f);
            const double MinX = FMath::Min(EnterX - 24.0, FMath::Min(ToLeft, Pos[Each.From].X));
            const double MaxX = FMath::Max(ExitX + 24.0, FMath::Max(FromRight, Pos[Each.To].X + ToShape.Width));
            const double MinWireY = FMath::Min(Pos[Each.From].Y, Pos[Each.To].Y) - 32.0;
            double BandBottom = FMath::Max(Pos[Each.From].Y + FromShape.Height, Pos[Each.To].Y + ToShape.Height);
            bool bCrossesIntervening = false;

            // 1. Cover all placed nodes in the same region(s) across [MinX, MaxX], including pure data sub-rows.
            for (int32 Other = 0; Other < Count; ++Other)
            {
                if (!IsPlaced(Other))
                {
                    continue;
                }
                if (Region[Other] != Region[Each.From] && Region[Other] != Region[Each.To])
                {
                    continue;
                }
                const FBox2D OtherBox = BoxAt(Other, Pos[Other]);
                if (OtherBox.Max.X >= MinX && OtherBox.Min.X <= MaxX && OtherBox.Max.Y >= MinWireY)
                {
                    BandBottom = FMath::Max(BandBottom, OtherBox.Max.Y);
                    if (Other != Each.From && Other != Each.To)
                    {
                        bCrossesIntervening = true;
                    }
                }
            }

            // 2. Iteratively expand BandBottom past any intervening placed node (any region) or comment obstacle
            //    whose full measured box overlaps [MinX, MaxX] and reaches into the corridor band.
            for (int32 Pass = 0; Pass < 16; ++Pass)
            {
                bool bExpanded = false;
                const double ReachY = BandBottom + K.RegionGap * 0.5;
                for (int32 Other = 0; Other < Count; ++Other)
                {
                    if (!IsPlaced(Other))
                    {
                        continue;
                    }
                    const FBox2D OtherBox = BoxAt(Other, Pos[Other]);
                    if (OtherBox.Max.X >= MinX && OtherBox.Min.X <= MaxX &&
                        OtherBox.Max.Y >= MinWireY && OtherBox.Min.Y <= ReachY)
                    {
                        if (Other != Each.From && Other != Each.To)
                        {
                            bCrossesIntervening = true;
                        }
                        if (OtherBox.Max.Y > BandBottom + 0.5)
                        {
                            BandBottom = OtherBox.Max.Y;
                            bExpanded = true;
                        }
                    }
                }
                for (const FBox2D& Obstacle : ObstacleAt)
                {
                    if (!Obstacle.bIsValid)
                    {
                        continue;
                    }
                    if (Obstacle.Max.X >= MinX && Obstacle.Min.X <= MaxX &&
                        Obstacle.Max.Y >= MinWireY && Obstacle.Min.Y <= ReachY)
                    {
                        bCrossesIntervening = true;
                        if (Obstacle.Max.Y > BandBottom + 0.5)
                        {
                            BandBottom = Obstacle.Max.Y;
                            bExpanded = true;
                        }
                    }
                }
                if (!bExpanded)
                {
                    break;
                }
            }

            if (HorizontalBackSpan < 240.0 && !bCrossesIntervening)
            {
                continue;
            }

            int32& Stagger = RegionStagger.FindOrAdd(Region[Each.From]);
            double CorridorY = BandBottom + K.RegionGap * 0.5 + Stagger * 32.0;
            // Nudge EnterX left if the vertical rise segment from CorridorY up to To's exec pin would
            // cut through placed nodes (e.g. pure data inputs sitting below/left of To; cases 02 & 06).
            double AdjustedEnterX = EnterX;
            const double ToPinY = Pos[Each.To].Y + ExecLine(ToShape);
            for (int32 RisePass = 0; RisePass < 8; ++RisePass)
            {
                const double RiseTop = FMath::Min(ToPinY, CorridorY);
                const double RiseBot = FMath::Max(ToPinY, CorridorY);
                const FBox2D RiseStrip(FVector2D(AdjustedEnterX - 10.0, RiseTop + 4.0),
                                       FVector2D(AdjustedEnterX + 10.0, RiseBot - 4.0));
                bool bHit = false;
                for (int32 Other = 0; Other < Count; ++Other)
                {
                    if (!IsPlaced(Other) || Other == Each.From || Other == Each.To)
                    {
                        continue;
                    }
                    const FBox2D OtherBox = BoxAt(Other, Pos[Other]);
                    if (Cross(RiseStrip, OtherBox))
                    {
                        AdjustedEnterX = OtherBox.Min.X - 28.0;
                        bHit = true;
                        break;
                    }
                }
                if (!bHit)
                {
                    break;
                }
            }
            bool bFoundClear = false;
            for (int32 Try = 0; Try < 48; ++Try)
            {
                const FVector2D CandA(ExitX, CorridorY);
                const FVector2D CandB(AdjustedEnterX, CorridorY);
                if (IsKnotPointFree(CandA) && IsKnotPointFree(CandB))
                {
                    // Ensure the horizontal corridor segment itself clears all placed nodes and comment obstacles.
                    const FBox2D CorridorBar(FVector2D(FMath::Min(ExitX, AdjustedEnterX), CorridorY - 14.0),
                                             FVector2D(FMath::Max(ExitX, AdjustedEnterX), CorridorY + 14.0));
                    bool bBarClear = true;
                    for (int32 Other = 0; Other < Count; ++Other)
                    {
                        if (IsPlaced(Other) && Cross(CorridorBar, BoxAt(Other, Pos[Other])))
                        {
                            CorridorY = FMath::Max(CorridorY + 32.0, BoxAt(Other, Pos[Other]).Max.Y + 32.0);
                            bBarClear = false;
                            break;
                        }
                    }
                    if (bBarClear)
                    {
                        for (const FBox2D& Obstacle : ObstacleAt)
                        {
                            if (Obstacle.bIsValid && Cross(CorridorBar, Obstacle))
                            {
                                CorridorY = FMath::Max(CorridorY + 32.0, Obstacle.Max.Y + 32.0);
                                bBarClear = false;
                                break;
                            }
                        }
                    }
                    if (bBarClear)
                    {
                        FRowBreak Route;
                        Route.Link = Link;
                        Route.A = CandA;
                        Route.B = CandB;
                        Breaks.Add(Route);
                        const FVector2D BoxA(FMath::RoundToInt(CandA.X - 16.0), FMath::RoundToInt(CandA.Y - 12.0));
                        const FVector2D BoxB(FMath::RoundToInt(CandB.X - 16.0), FMath::RoundToInt(CandB.Y - 12.0));
                        KnotBoxes.Emplace(BoxA, BoxA + FVector2D(32.0, 24.0));
                        KnotBoxes.Emplace(BoxB, BoxB + FVector2D(32.0, 24.0));
                        ++Stagger;
                        bFoundClear = true;
                        break;
                    }
                }
                else
                {
                    CorridorY += 32.0;
                }
            }
            (void)bFoundClear;
        }
    }

    // Before adding knots, try small local moves of pure nodes. Compare only
    // incident splines and wires that the moved box can obstruct.
    void ClearDirectInputs()
    {
        if (!K.bRouteLongDataEdges || Count > 512 ||
            P.Links.Num() > 1024) { return; }
        for (int32 I = 0; I < Count; ++I) { if (!IsPlaced(I)) { return; } }
        const auto Start = [&](const FLink& L)
        {
            const FShape& S = P.Shapes[L.From];
            const auto& Pins = L.bExec ? S.ExecOut : S.DataOut;
            return Pos[L.From] + FVector2D(S.Width, Pins.IsValidIndex(L.FromPin) ? Pins[L.FromPin] : ExecLine(S));
        };
        const auto End = [&](const FLink& L)
        {
            const FShape& S = P.Shapes[L.To];
            return Pos[L.To] + FVector2D(0, !L.bExec && S.DataIn.IsValidIndex(L.ToPin) ? S.DataIn[L.ToPin] : ExecLine(S));
        };
        TArray<McpWireGeometry::FWire> Wires;
        TArray<FBox2D> Boxes;
        for (int32 I = 0; I < Count; ++I) { Boxes.Add(BoxAt(I, Pos[I])); }
        for (const FLink& L : P.Links) { Wires.Emplace(Start(L), End(L)); }
        TSet<int32> Routed;
        TArray<McpWireGeometry::FWire> Protected;
        TArray<FBox2D> Corners;
        const FVector2D Half(16, 12), Pin(16, 0);
        for (const FRowBreak& Br : Breaks)
        {
            if (!P.Links.IsValidIndex(Br.Link)) { return; }
            const FLink& L = P.Links[Br.Link];
            Routed.Add(Br.Link);
            Corners.Emplace(Br.A - Half, Br.A + Half);
            Protected.Emplace(Start(L), Br.A - Pin);
            if (!Br.bSingleKnot)
            {
                Corners.Emplace(Br.B - Half, Br.B + Half);
                Protected.Emplace(Br.A + Pin, Br.B - Pin);
            }
            Protected.Emplace((Br.bSingleKnot ? Br.A : Br.B) + Pin, End(L));
        }
        TArray<int32> Candidates;
        for (int32 E = 0; E < P.Links.Num(); ++E)
        {
            if (Routed.Contains(E)) { continue; }
            const FLink& L = P.Links[E];
            for (int32 I = 0; I < Count; ++I)
            {
                if (I == L.From || I == L.To || !Wires[E].Crosses(Boxes[I])) { continue; }
                Candidates.AddUnique(I);
                if (!L.bExec) { Candidates.AddUnique(L.From); Candidates.AddUnique(L.To); }
            }
        }
        // Move only unlocked pure nodes. A single fixed reader must not disable
        // the local search for every other input in an incremental edit.
        const auto Movable = [&](int32 N)
        {
            return IsFree(N) && IsPlaced(N) && !IsExecShape(P.Shapes[N]) &&
                   In[N].Num() + Out[N].Num() <= 32;
        };
        TArray<int32> Fanout;
        Fanout.Init(0, P.Links.Num());
        for (int32 E = 0; E < P.Links.Num(); ++E)
        {
            const FLink& L = P.Links[E];
            for (int32 Other : Out[L.From])
            {
                const FLink& Peer = P.Links[Other];
                if (!Peer.bExec && !Peer.bDelegate && Peer.FromPin == L.FromPin) { ++Fanout[E]; }
            }
        }
        const auto Weight = [&](int32 E)
        {
            return P.Links[E].bExec ? 1000000 : (Fanout[E] <= 2 ? 3 : 2);
        };
        const auto Search = [&](int32 N, int32 Partner)
        {
            const bool bPair = Partner != INDEX_NONE;
            const auto Moving = [&](int32 I) { return I == N || I == Partner; };
            const auto Cost = [&](const FVector2D& Delta)
            {
                const bool bCurrent = Delta.IsZero();
                int32 Score = 0;
                for (int32 M : {N, Partner})
                {
                    if (M == INDEX_NONE) { continue; }
                    const FBox2D Box = Boxes[M].ShiftBy(Delta);
                    if (!bCurrent)
                    {
                        const FBox2D Padded = Box.ExpandBy(K.NodePad);
                        for (int32 I = 0; I < Count; ++I)
                        {
                            if (!Moving(I) && Cross(Padded, Boxes[I])) { return MAX_int32; }
                        }
                        for (const FBox2D& Other : ObstacleAt)
                        {
                            if (Other.bIsValid && Cross(Padded, Other)) { return MAX_int32; }
                        }
                        for (const FBox2D& Corner : Corners) { if (Cross(Padded, Corner)) { return MAX_int32; } }
                        for (const auto& Segment : Protected) { if (Segment.Crosses(Box)) { return MAX_int32; } }
                    }
                }
                for (int32 E = 0; E < P.Links.Num(); ++E)
                {
                    const FLink& L = P.Links[E];
                    const bool bFrom = Moving(L.From), bTo = Moving(L.To);
                    if (!bFrom && !bTo)
                    {
                        if (Routed.Contains(E)) { continue; }
                        if (Wires[E].Crosses(Boxes[N].ShiftBy(Delta)) ||
                            (bPair && Wires[E].Crosses(Boxes[Partner].ShiftBy(Delta)))) { Score += Weight(E); }
                        continue;
                    }
                    if (Routed.Contains(E) || L.bDelegate) { return MAX_int32; }
                    const FVector2D A = Start(L), B = End(L);
                    const FVector2D NewA = bFrom ? A + Delta : A;
                    const FVector2D NewB = bTo ? B + Delta : B;
                    if (NewA.X - NewB.X > FMath::Max(-16.0, A.X - B.X)) { return MAX_int32; }
                    const McpWireGeometry::FWire Wire(NewA, NewB);
                    for (int32 I = 0; I < Count; ++I)
                    {
                        if (I == L.From || I == L.To) { continue; }
                        if (Wire.Crosses(Moving(I) ? Boxes[I].ShiftBy(Delta) : Boxes[I]))
                        {
                            Score += Weight(E);
                            break;
                        }
                    }
                }
                return Score;
            };
            int32 Best = Cost(FVector2D::ZeroVector);
            if (Best == 0 || Best == MAX_int32) { return; }
            FVector2D Pick = FVector2D::ZeroVector;
            for (double D : {24., 48., 80., 120., 160., 224., 288.})
            {
                if (!K.bAllowMovingExisting && D > 120.) { break; }
                for (const FVector2D& Offset : {FVector2D(-D,0), FVector2D(D,0), FVector2D(0,D), FVector2D(0,-D),
                    FVector2D(-D,-D), FVector2D(D,-D), FVector2D(-D,D), FVector2D(D,D)})
                {
                    const int32 Score = Cost(Offset);
                    if (Score < Best) { Best = Score; Pick = Offset; }
                    if (Best == 0) { break; }
                }
                if (Best == 0) { break; }
            }
            if (Pick.IsZero()) { return; }
            for (int32 M : {N, Partner})
            {
                if (M == INDEX_NONE) { continue; }
                Pos[M] += Pick;
                Boxes[M] = BoxAt(M, Pos[M]);
            }
            for (int32 E = 0; E < P.Links.Num(); ++E)
            {
                const FLink& L = P.Links[E];
                if (Moving(L.From) || Moving(L.To)) { Wires[E] = McpWireGeometry::FWire(Start(L), End(L)); }
            }
        };
        for (int32 N : Candidates) { if (Movable(N)) { Search(N, INDEX_NONE); } }
        // A private expression and its reader can slide together even when neither
        // has sufficient clearance to move alone.
        for (int32 N : Candidates)
        {
            if (!Movable(N) || Out[N].Num() != 1) { continue; }
            const int32 Reader = P.Links[Out[N][0]].To;
            if (Reader != N && Movable(Reader)) { Search(N, Reader); }
        }
        for (int32 I = Candidates.Num() - 1; I >= 0; --I)
        {
            if (Movable(Candidates[I])) { Search(Candidates[I], INDEX_NONE); }
        }
    }

    // Compare bypasses only for data splines that actually hit another node.
    void RouteLongDataEdges()
    {
        TSet<int32> AlreadyRouted;
        TArray<FBox2D> KnotBoxes;
        for (const FRowBreak& Existing : Breaks)
        {
            AlreadyRouted.Add(Existing.Link);
            const int32 PtCount = Existing.bSingleKnot ? 1 : 2;
            const FVector2D Pts[2] = {Existing.A, Existing.B};
            for (int32 Idx = 0; Idx < PtCount; ++Idx)
            {
                const FVector2D At(FMath::RoundToInt(Pts[Idx].X - 16.0), FMath::RoundToInt(Pts[Idx].Y - 12.0));
                KnotBoxes.Emplace(At, At + FVector2D(32.0, 24.0));
            }
        }
        auto IsKnotPointFree = [&](const FVector2D& Centre, bool bAllowSharedTrunk = false, const FVector2D* SharedTrunk = nullptr) -> bool
        {
            const FVector2D At(FMath::RoundToInt(Centre.X - 16.0), FMath::RoundToInt(Centre.Y - 12.0));
            const FBox2D Candidate(At - FVector2D(4.0, 4.0), At + FVector2D(36.0, 28.0));
            for (int32 Node = 0; Node < Count; ++Node)
            {
                if (IsPlaced(Node) && Cross(Candidate, BoxAt(Node, Pos[Node])))
                {
                    return false;
                }
            }
            for (const FBox2D& Obstacle : ObstacleAt)
            {
                if (Obstacle.bIsValid && Cross(Candidate, Obstacle))
                {
                    return false;
                }
            }
            for (const FBox2D& ExistingKnot : KnotBoxes)
            {
                if (bAllowSharedTrunk && SharedTrunk)
                {
                    const FVector2D SharedAt(FMath::RoundToInt(SharedTrunk->X - 16.0), FMath::RoundToInt(SharedTrunk->Y - 12.0));
                    if (FMath::IsNearlyEqual(ExistingKnot.Min.X, SharedAt.X, 1.0) &&
                        FMath::IsNearlyEqual(ExistingKnot.Min.Y, SharedAt.Y, 1.0))
                    {
                        continue;
                    }
                }
                if (Cross(Candidate, ExistingKnot))
                {
                    return false;
                }
            }
            return true;
        };
        // Node positions are final here. Reuse obstacle boxes across route candidates.
        struct FObstacle { int32 Index; FBox2D Box; };
        TArray<FObstacle> Obstacles;
        Obstacles.Reserve(Count);
        for (int32 Node = 0; Node < Count; ++Node)
        {
            if (IsPlaced(Node)) { Obstacles.Add(FObstacle{Node, BoxAt(Node, Pos[Node])}); }
        }
        Obstacles.Sort([](const FObstacle& A, const FObstacle& B) { return A.Box.Min.X < B.Box.Min.X; });
        auto CountSplineNodeCrossings = [&](const FVector2D& P0, const FVector2D& P1, int32 IgnoreA, int32 IgnoreB) -> int32
        {
            const McpWireGeometry::FWire Wire(P0, P1);
            int32 Crossings = 0;
            for (const FObstacle& Obstacle : Obstacles)
            {
                if (Obstacle.Box.Min.X > Wire.MaxX()) { break; }
                if (Obstacle.Index != IgnoreA && Obstacle.Index != IgnoreB && Wire.Crosses(Obstacle.Box))
                {
                    ++Crossings;
                }
            }
            return Crossings;
        };

        // Group candidate data links by (From, FromPin) so fanout pins can share a vertical trunk knot.
        struct FDataEdgeCandidate
        {
            int32 Link = INDEX_NONE;
            FVector2D FromPt = FVector2D::ZeroVector;
            FVector2D ToPt = FVector2D::ZeroVector;
            int32 DirectCrossings = 0;
        };
        TMap<uint64, TArray<FDataEdgeCandidate>> BySourcePin;
        for (int32 Link = 0; Link < P.Links.Num(); ++Link)
        {
            const FLink& Each = P.Links[Link];
            if (Each.bExec || Each.bDelegate || AlreadyRouted.Contains(Link) || !IsPlaced(Each.From) || !IsPlaced(Each.To))
            {
                continue;
            }
            const bool bEligible = (K.bRouteLongDataEdges && (IsFree(Each.From) || IsFree(Each.To))) || Each.bWasAutoRouted;
            if (!bEligible)
            {
                continue;
            }
            const FShape& FromShape = P.Shapes[Each.From];
            const FShape& ToShape = P.Shapes[Each.To];
            if (!FromShape.DataOut.IsValidIndex(Each.FromPin) || !ToShape.DataIn.IsValidIndex(Each.ToPin))
            {
                continue;
            }
            const FVector2D FromPt(Pos[Each.From].X + FromShape.Width, Pos[Each.From].Y + FromShape.DataOut[Each.FromPin]);
            const FVector2D ToPt(Pos[Each.To].X, Pos[Each.To].Y + ToShape.DataIn[Each.ToPin]);
            const int32 DirectCrossings = CountSplineNodeCrossings(FromPt, ToPt, Each.From, Each.To);
            // Keep clear splines direct, even on steep, shared and previously routed links.
            if (DirectCrossings == 0) { continue; }
            const uint64 Key = (static_cast<uint64>(static_cast<uint32>(Each.From)) << 32) | static_cast<uint32>(Each.FromPin);
            BySourcePin.FindOrAdd(Key).Add({Link, FromPt, ToPt, DirectCrossings});
        }

        auto PointsClearOfEachOther = [](const FVector2D& A, const FVector2D& B) -> bool
        {
            return FMath::Abs(A.X - B.X) >= 36.0 || FMath::Abs(A.Y - B.Y) >= 28.0;
        };

        // Unified route scoring: penalizes node crossings heavily, then backward/Y-reversal U-turns, detour length, and knot count.
        auto ScoreRoute = [&](const FVector2D& FromPt, const FVector2D& ToPt, const TArrayView<const FVector2D> Knots,
                              int32 IgnoreA, int32 IgnoreB, bool bReusesSharedTrunk, int32* OutCrossings = nullptr) -> double
        {
            const double MinY = FMath::Min(FromPt.Y, ToPt.Y);
            const double MaxY = FMath::Max(FromPt.Y, ToPt.Y);
            double PathLen = 0.0;
            double BacktrackX = 0.0;
            double OvershootY = 0.0;
            int32 TotalCrossings = 0;

            FVector2D Prev = FromPt;
            for (const FVector2D& Pt : Knots)
            {
                PathLen += (Pt - Prev).Size();
                if (Pt.X < Prev.X)
                {
                    BacktrackX += (Prev.X - Pt.X);
                }
                if (Pt.Y < MinY)
                {
                    OvershootY += (MinY - Pt.Y);
                }
                else if (Pt.Y > MaxY)
                {
                    OvershootY += (Pt.Y - MaxY);
                }
                // Use the same input/output anchors as the 32-unit reroute node.
                const FVector2D Center(FMath::RoundToInt(Pt.X), FMath::RoundToInt(Pt.Y));
                TotalCrossings += CountSplineNodeCrossings(Prev, Center - FVector2D(16, 0), IgnoreA, IgnoreB);
                Prev = Center + FVector2D(16, 0);
            }
            PathLen += (ToPt - Prev).Size();
            if (ToPt.X < Prev.X)
            {
                BacktrackX += (Prev.X - ToPt.X);
            }
            TotalCrossings += CountSplineNodeCrossings(Prev, ToPt, IgnoreA, IgnoreB);
            if (OutCrossings)
            {
                *OutCrossings = TotalCrossings;
            }

            const double KnotPenalty = Knots.Num() == 0
                ? 0.0
                : (bReusesSharedTrunk ? 360.0 : 480.0) * static_cast<double>(Knots.Num());
            return static_cast<double>(TotalCrossings) * 2000.0 +
                   BacktrackX * 2.0 +
                   OvershootY * 3.0 +
                   PathLen +
                   KnotPenalty;
        };

        TArray<uint64> Keys;
        BySourcePin.GetKeys(Keys);
        Keys.Sort();
        int32 BusLaneIndex = 0;
        for (const uint64 Key : Keys)
        {
            TArray<FDataEdgeCandidate>& Edges = BySourcePin[Key];
            Edges.Sort([](const FDataEdgeCandidate& A, const FDataEdgeCandidate& B)
            {
                if (A.ToPt.Y != B.ToPt.Y) { return A.ToPt.Y < B.ToPt.Y; }
                if (A.ToPt.X != B.ToPt.X) { return A.ToPt.X < B.ToPt.X; }
                return A.Link < B.Link;
            });

            // Pick a shared trunk X near the source output for forward multi-consumer fanout.
            const FVector2D SharedFrom = Edges[0].FromPt;
            const double BaseTrunkX = SharedFrom.X + FMath::Max(32.0f, K.DataGap * 0.75f);
            bool bHasSharedTrunk = false;
            FVector2D SharedTrunkPt = FVector2D::ZeroVector;
            if (Edges.Num() >= 2)
            {
                for (int32 Try = 0; Try < 8; ++Try)
                {
                    const FVector2D CandA(BaseTrunkX + Try * 32.0, SharedFrom.Y);
                    if (IsKnotPointFree(CandA))
                    {
                        SharedTrunkPt = CandA;
                        bHasSharedTrunk = true;
                        break;
                    }
                }
            }

            bool bSharedTrunkCommitted = false;
            for (const FDataEdgeCandidate& Cand : Edges)
            {
                const FLink& Each = P.Links[Cand.Link];
                const double DirectScore = ScoreRoute(Cand.FromPt, Cand.ToPt, {}, Each.From, Each.To, false);
                struct FBestCandidate
                {
                    bool bValid = false;
                    bool bSingleKnot = false;
                    bool bUsesSharedTrunk = false;
                    FVector2D A = FVector2D::ZeroVector;
                    FVector2D B = FVector2D::ZeroVector;
                    double Score = TNumericLimits<double>::Max();
                    int32 Crossings = MAX_int32;
                };
                FBestCandidate Best;

                auto ConsiderSingle = [&](const FVector2D& K1)
                {
                    if (!IsKnotPointFree(K1))
                    {
                        return;
                    }
                    const FVector2D Pts[1] = {K1};
                    int32 Crossings = 0;
                    const double Score = ScoreRoute(Cand.FromPt, Cand.ToPt, Pts, Each.From, Each.To, false, &Crossings);
                    if (Crossings < Best.Crossings || (Crossings == Best.Crossings && Score < Best.Score))
                    {
                        Best = {true, true, false, K1, K1, Score, Crossings};
                    }
                };
                auto ConsiderPair = [&](const FVector2D& K1, const FVector2D& K2, bool bUsesShared)
                {
                    if (!PointsClearOfEachOther(K1, K2))
                    {
                        return;
                    }
                    if (!IsKnotPointFree(K1, bUsesShared && bSharedTrunkCommitted, &SharedTrunkPt) ||
                        !IsKnotPointFree(K2))
                    {
                        return;
                    }
                    const FVector2D Pts[2] = {K1, K2};
                    int32 Crossings = 0;
                    const double Score = ScoreRoute(Cand.FromPt, Cand.ToPt, Pts, Each.From, Each.To, bUsesShared, &Crossings);
                    if (Crossings < Best.Crossings || (Crossings == Best.Crossings && Score < Best.Score))
                    {
                        Best = {true, false, bUsesShared, K1, K2, Score, Crossings};
                    }
                };

                const bool bForward = Cand.ToPt.X >= Cand.FromPt.X + 40.0;
                if (bForward)
                {
                    const double MidX = (Cand.FromPt.X + Cand.ToPt.X) * 0.5;
                    const double MidY = (Cand.FromPt.Y + Cand.ToPt.Y) * 0.5;
                    // 1-knot elbow candidates are ONLY evaluated when the direct wire actually crosses a node (case 01).
                    {
                        const double Gap = FMath::Max(36.0, static_cast<double>(K.DataGap) * 0.75);
                        if (Cand.ToPt.X - Cand.FromPt.X >= Gap * 2.0)
                        {
                            ConsiderSingle(FVector2D(Cand.FromPt.X + Gap, Cand.ToPt.Y));
                            ConsiderSingle(FVector2D(Cand.ToPt.X - Gap, Cand.FromPt.Y));
                        }
                        for (int32 TryY = 1; TryY <= 8; ++TryY)
                        {
                            const double DeltaY = (TryY % 2 == 1 ? 1.0 : -1.0) * ((TryY + 1) / 2) * 56.0;
                            ConsiderSingle(FVector2D(MidX, MidY + DeltaY));
                        }
                    }

                    // 2-knot shared vertical trunk for multi-consumer fanout.
                    if (bHasSharedTrunk && Cand.ToPt.X >= SharedTrunkPt.X + 48.0)
                    {
                        for (int32 Offset = 0; Offset <= 2; ++Offset)
                        {
                            const FVector2D CandB(SharedTrunkPt.X, Cand.ToPt.Y + Offset * 28.0);
                            ConsiderPair(SharedTrunkPt, CandB, /*bUsesShared=*/true);
                        }
                    }

                    // 2-knot vertical drop before consumer / mid-gap.
                    {
                        const double PreferX = Cand.ToPt.X - FMath::Max(32.0f, K.DataGap * 0.75f);
                        TArray<double, TInlineAllocator<8>> TryBusXs;
                        for (int32 Try = 0; Try < 6; ++Try)
                        {
                            const double BusX = PreferX - Try * 32.0;
                            if (BusX <= Cand.FromPt.X + 20.0) { break; }
                            TryBusXs.Add(BusX);
                        }
                        TryBusXs.Add(MidX);
                        for (const double BusX : TryBusXs)
                        {
                            ConsiderPair(FVector2D(BusX, Cand.FromPt.Y), FVector2D(BusX, Cand.ToPt.Y), false);
                        }
                    }

                    // 2-knot upper/lower horizontal corridor when intervening nodes block direct path.
                    {
                        const double ExitX = Cand.FromPt.X + 36.0 + (BusLaneIndex % 4) * 28.0;
                        const double EnterX = Cand.ToPt.X - 36.0;
                        if (EnterX - ExitX >= 48.0)
                        {
                            for (int32 TryY = 1; TryY <= 20; ++TryY)
                            {
                                const double DeltaY = (TryY % 2 == 1 ? 1.0 : -1.0) * ((TryY + 1) / 2) * 56.0;
                                ConsiderPair(FVector2D(ExitX, MidY + DeltaY), FVector2D(EnterX, MidY + DeltaY), false);
                            }
                        }
                    }
                }
                else
                {
                    // Backward data wire: evaluate upper/lower horizontal corridors with FULL 3-leg obstacle checks.
                    const double ExitX = Cand.FromPt.X + 36.0 + (BusLaneIndex % 4) * 28.0;
                    const double EnterX = Cand.ToPt.X - 36.0;
                    for (int32 TryY = 0; TryY < 16; ++TryY)
                    {
                        const double DeltaY = (TryY == 0) ? 0.0 : ((TryY % 2 == 1 ? 1.0 : -1.0) * ((TryY + 1) / 2) * 48.0);
                        ConsiderPair(FVector2D(ExitX, Cand.ToPt.Y + DeltaY), FVector2D(EnterX, Cand.ToPt.Y + DeltaY), false);
                    }
                }

                // Reserve a short entrance to the reader. A straight shared run with
                // one tap is preferable to overlapping S-curves from the same pin.
                if (Best.Crossings > 0)
                {
                    for (double Gap : {32.0, 52.0, 80.0, 112.0})
                    {
                        ConsiderSingle(FVector2D(Cand.ToPt.X - Gap, Cand.FromPt.Y));
                        if (Best.Crossings == 0) { break; }
                    }
                }
                if (Best.Crossings > 0 && bForward)
                {
                    // Fixed mid-point offsets miss narrow empty strips. Search actual
                    // obstacle boundaries and vary both ends of the horizontal run.
                    TArray<double> Lanes;
                    for (const FObstacle& Obstacle : Obstacles)
                    {
                        if (Obstacle.Box.Min.X > Cand.ToPt.X) { break; }
                        if (Obstacle.Box.Max.X < Cand.FromPt.X) { continue; }
                        Lanes.AddUnique(Obstacle.Box.Max.Y + 32.0);
                        Lanes.AddUnique(Obstacle.Box.Min.Y - 32.0);
                    }
                    const double Middle = (Cand.FromPt.Y + Cand.ToPt.Y) * 0.5;
                    Lanes.Sort([Middle](double A, double B)
                    {
                        const double DA = FMath::Abs(A - Middle), DB = FMath::Abs(B - Middle);
                        return DA == DB ? A < B : DA < DB;
                    });
                    for (int32 L = 0; L < FMath::Min(24, Lanes.Num()); ++L)
                    {
                        if (FMath::Abs(Lanes[L] - Middle) > 720.0) { break; }
                        for (double Exit : {28.0, 64.0, 112.0})
                        {
                            for (double Entry : {28.0, 64.0, 112.0})
                            {
                                if (Cand.FromPt.X + Exit + Entry + 40.0 < Cand.ToPt.X)
                                {
                                    ConsiderPair({Cand.FromPt.X + Exit, Lanes[L]}, {Cand.ToPt.X - Entry, Lanes[L]}, false);
                                }
                            }
                        }
                        if (Best.Crossings == 0) { break; }
                    }
                }
                // A bypass must remove a real obstruction and justify its extra knots.
                if (Best.bValid && Best.Crossings < Cand.DirectCrossings && Best.Score + 120.0 < DirectScore)
                {
                    FRowBreak Route;
                    Route.Link = Cand.Link;
                    Route.A = Best.A;
                    Route.B = Best.bSingleKnot ? Best.A : Best.B;
                    Route.bSingleKnot = Best.bSingleKnot;
                    Breaks.Add(Route);

                    if (Best.bUsesSharedTrunk)
                    {
                        if (!bSharedTrunkCommitted)
                        {
                            const FVector2D BoxA(FMath::RoundToInt(Best.A.X - 16.0), FMath::RoundToInt(Best.A.Y - 12.0));
                            KnotBoxes.Emplace(BoxA, BoxA + FVector2D(32.0, 24.0));
                            bSharedTrunkCommitted = true;
                        }
                        if (!Best.bSingleKnot)
                        {
                            const FVector2D BoxB(FMath::RoundToInt(Best.B.X - 16.0), FMath::RoundToInt(Best.B.Y - 12.0));
                            KnotBoxes.Emplace(BoxB, BoxB + FVector2D(32.0, 24.0));
                        }
                    }
                    else
                    {
                        const FVector2D BoxA(FMath::RoundToInt(Best.A.X - 16.0), FMath::RoundToInt(Best.A.Y - 12.0));
                        KnotBoxes.Emplace(BoxA, BoxA + FVector2D(32.0, 24.0));
                        if (!Best.bSingleKnot)
                        {
                            const FVector2D BoxB(FMath::RoundToInt(Best.B.X - 16.0), FMath::RoundToInt(Best.B.Y - 12.0));
                            KnotBoxes.Emplace(BoxB, BoxB + FVector2D(32.0, 24.0));
                        }
                    }
                }
            }
            ++BusLaneIndex;
        }
    }
};
} // namespace RuledSteps

FSolution Solve(const FProblem& Problem, const FParams& Params)
{
    RuledSteps::FSolver Solver(Problem, Params);
    return Solver.Run();
}
} // namespace McpRuled
