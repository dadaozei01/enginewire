#include "Foundation/GraphLayout/McpRuled.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Foundation/GraphLayout/McpWireGeometry.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMcpRuledTest, "EngineWire.Foundation.GraphLayout.Ruled",
                                 EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace McpRuledTestShapes
{
using McpRuled::FShape;

// An exec node: exec in and out at Line, data inputs one row apart below it.
FShape Exec(float Width, float Line, int32 Inputs = 0, int32 ExecOuts = 1)
{
    FShape Shape;
    Shape.Width = Width;
    Shape.ExecIn = Line;
    for (int32 Out = 0; Out < ExecOuts; ++Out)
    {
        Shape.ExecOut.Add(Line + Out * 26.0f);
    }
    for (int32 In = 0; In < Inputs; ++In)
    {
        Shape.DataIn.Add(Line + (In + 1) * 26.0f);
    }
    Shape.Height = Line + FMath::Max(Inputs, ExecOuts - 1) * 26.0f + 23.0f;
    return Shape;
}

FShape Event(float Width)
{
    FShape Shape = Exec(Width, 44.0f);
    Shape.ExecIn = -1.0f;
    return Shape;
}

// A variable read: one output in the middle of a 32 tall pill.
FShape Pill(float Width = 120.0f)
{
    FShape Shape;
    Shape.Width = Width;
    Shape.Height = 32.0f;
    Shape.DataOut.Add(16.0f);
    return Shape;
}

// A pure node with Inputs inputs 26 apart from 44 and one output.
FShape Pure(int32 Inputs)
{
    FShape Shape;
    Shape.Width = 160.0f;
    for (int32 In = 0; In < Inputs; ++In)
    {
        Shape.DataIn.Add(44.0f + In * 26.0f);
    }
    Shape.DataOut.Add(44.0f);
    Shape.Height = 44.0f + (Inputs - 1) * 26.0f + 23.0f;
    return Shape;
}
} // namespace McpRuledTestShapes

// Known answers for the house style: a row's exec pins level whatever each node's pin offset; inputs one column left
// of their reader, a pair centred on its pins, three evenly spread with the middle level with the second pin; deeper
// data under the row; a node that stays is not moved and a new chain goes on right of it; a second exec output starts
// a row of its own below; an over-long row breaks with two reroutes between the rows.
bool FMcpRuledTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    using namespace McpRuledTestShapes;
    using McpRuled::FLink;
    using McpRuled::FProblem;
    using McpRuled::FSolution;
    const McpRuled::FParams Params;

    // Event -> Set (exec at 28) -> call with a subtitle (exec at 60): one white line.
    {
        FProblem Chain;
        Chain.Shapes = {Event(200.0f), Exec(180.0f, 28.0f), Exec(260.0f, 60.0f)};
        Chain.Links = {{0, 0, 1, 0, true}, {1, 0, 2, 0, true}};
        Chain.Free = {true, true, true};
        Chain.Pos.Init(FVector2D::ZeroVector, 3);
        Chain.Origin = FVector2D(100.0, 300.0);
        const FSolution Out = McpRuled::Solve(Chain, Params);
        TestEqual(TEXT("the root's white line is at the origin"), Out.Pos[0].Y + 44.0, 300.0, 1e-3);
        TestEqual(TEXT("Set's exec pin level with the event's"), Out.Pos[1].Y + 28.0, 300.0, 1e-3);
        TestEqual(TEXT("the subtitled call's exec pin level too"), Out.Pos[2].Y + 60.0, 300.0, 1e-3);
        TestEqual(TEXT("exec nodes ExecGap apart"), Out.Pos[1].X, 100.0 + 200.0 + Params.ExecGap, 1e-3);
        TestEqual(TEXT("and the next one"), Out.Pos[2].X, Out.Pos[1].X + 180.0 + Params.ExecGap, 1e-3);
    }

    // A pure node reading two variables: the pair centred on its two pins, one column left of it.
    {
        FProblem Pair;
        Pair.Shapes = {Pure(2), Pill(), Pill()};
        Pair.Links = {{1, 0, 0, 0, false}, {2, 0, 0, 1, false}};
        Pair.Free = {false, true, true};
        Pair.Pos = {FVector2D(1000.0, 0.0), FVector2D::ZeroVector, FVector2D::ZeroVector};
        const FSolution Out = McpRuled::Solve(Pair, Params);
        TestTrue(TEXT("a node that stays is not moved"), Out.Pos[0].Equals(FVector2D(1000.0, 0.0)));
        TestEqual(TEXT("the inputs' right edge DataGap left of the reader"), Out.Pos[1].X + 120.0, 1000.0 - Params.DataGap, 1e-3);
        TestEqual(TEXT("the two in one column"), Out.Pos[2].X, Out.Pos[1].X, 1e-3);
        const double Middle = (Out.Pos[1].Y + 16.0 + Out.Pos[2].Y + 16.0) * 0.5;
        TestEqual(TEXT("the pair's outputs centred on the two input pins"), Middle, (44.0 + 70.0) * 0.5, 1e-3);
        TestTrue(TEXT("the two do not overlap"), Out.Pos[2].Y >= Out.Pos[1].Y + 32.0 + Params.InputGap - 1e-3);
    }

    // Three inputs: evenly spread, the middle one level with the second pin.
    {
        FProblem Three;
        Three.Shapes = {Pure(3), Pill(), Pill(), Pill()};
        Three.Links = {{1, 0, 0, 0, false}, {2, 0, 0, 1, false}, {3, 0, 0, 2, false}};
        Three.Free = {false, true, true, true};
        Three.Pos = {FVector2D(0.0, 0.0), FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector};
        const FSolution Out = McpRuled::Solve(Three, Params);
        TestEqual(TEXT("the middle input level with the second pin"), Out.Pos[2].Y + 16.0, 70.0, 1e-3);
        TestEqual(TEXT("evenly spread"), Out.Pos[2].Y - Out.Pos[1].Y, Out.Pos[3].Y - Out.Pos[2].Y, 1e-3);
    }

    // An exec node reading a pure node that reads a variable: that data goes below the row.
    {
        FProblem Deep;
        Deep.Shapes = {Event(200.0f), Exec(200.0f, 44.0f, 1), Pure(1), Pill()};
        Deep.Links = {{0, 0, 1, 0, true}, {2, 0, 1, 0, false}, {3, 0, 2, 0, false}};
        Deep.Free = {true, true, true, true};
        Deep.Pos.Init(FVector2D::ZeroVector, 4);
        const FSolution Out = McpRuled::Solve(Deep, Params);
        const double RowBottom = FMath::Max(Out.Pos[0].Y + Deep.Shapes[0].Height, Out.Pos[1].Y + Deep.Shapes[1].Height);
        TestTrue(TEXT("two columns of data sit under the exec row"), Out.Pos[2].Y >= RowBottom + Params.LaneGap - 1e-3 && Out.Pos[3].Y >= RowBottom);
        TestTrue(TEXT("each producer left of its reader"), Out.Pos[2].X + 160.0 <= Out.Pos[1].X && Out.Pos[3].X + 120.0 <= Out.Pos[2].X);
        TestTrue(TEXT("the reader still clears the event"), Out.Pos[1].X >= Out.Pos[0].X + 200.0 + Params.ExecGap - 1e-3);
    }

    // A new chain hung off a node that stays goes on right of it, exec pins level; a second exec output gets a row below.
    {
        FProblem Branch;
        Branch.Shapes = {Exec(200.0f, 44.0f), Exec(176.0f, 44.0f, 0, 2), Exec(200.0f, 28.0f), Exec(200.0f, 28.0f)};
        Branch.Links = {{0, 0, 1, 0, true}, {1, 0, 2, 0, true}, {1, 1, 3, 0, true}};
        Branch.Free = {false, true, true, true};
        Branch.Pos = {FVector2D(500.0, 500.0), FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector};
        const FSolution Out = McpRuled::Solve(Branch, Params);
        TestEqual(TEXT("the new node right of the one that stays"), Out.Pos[1].X, 500.0 + 200.0 + Params.ExecGap, 1e-3);
        TestEqual(TEXT("its exec pin level with it"), Out.Pos[1].Y + 44.0, 544.0, 1e-3);
        TestEqual(TEXT("True goes on in the row"), Out.Pos[2].Y + 28.0, 544.0, 1e-3);
        TestTrue(TEXT("False starts right of the branch"), Out.Pos[3].X >= Out.Pos[1].X + 176.0);
        TestTrue(TEXT("below the row"), Out.Pos[3].Y >= Out.Pos[2].Y + Branch.Shapes[2].Height + Params.RowGap - 1e-3);
    }

    // A chain going on from a node that stays, its data hanging over another region below the row: it slides right,
    // keeps the line level, and its data clears that region.
    {
        FProblem Blocked;
        Blocked.Shapes = {Exec(200.0f, 44.0f), Exec(200.0f, 44.0f, 1), Pure(1), Pill()};
        Blocked.Links = {{0, 0, 1, 0, true}, {2, 0, 1, 0, false}, {3, 0, 2, 0, false}};
        Blocked.Free = {false, true, true, true};
        Blocked.Pos.Init(FVector2D::ZeroVector, 4);
        const FBox2D Other(FVector2D(0.0, 160.0), FVector2D(400.0, 300.0));
        Blocked.Obstacles = {Other};
        const FSolution Out = McpRuled::Solve(Blocked, Params);
        TestEqual(TEXT("its exec pin still level with the node it goes on from"), Out.Pos[1].Y, 0.0, 1e-3);
        bool bClear = true;
        for (int32 Node = 1; Node < 4; ++Node)
        {
            const FBox2D Box(Out.Pos[Node], Out.Pos[Node] + FVector2D(Blocked.Shapes[Node].Width, Blocked.Shapes[Node].Height));
            bClear &= !Box.ExpandBy(Params.RegionGap - 1.0).Intersect(Other);
        }
        TestTrue(TEXT("its data keeps RegionGap from the other region"), bClear);
    }

    // A lone variable read into an exec node sits in the gap before it, below the white wire, not across it.
    {
        FProblem Lone;
        Lone.Shapes = {Event(200.0f), Exec(200.0f, 44.0f, 1), Pill()};
        Lone.Links = {{0, 0, 1, 0, true}, {2, 0, 1, 0, false}};
        Lone.Free.Init(true, 3);
        Lone.Pos.Init(FVector2D::ZeroVector, 3);
        const FSolution Out = McpRuled::Solve(Lone, Params);
        const double Line = Out.Pos[1].Y + 44.0;
        TestTrue(TEXT("the read's top keeps clear below the white wire"), Out.Pos[2].Y >= Line + 16.0 - 1e-3);
        TestTrue(TEXT("one column left of its reader"), FMath::IsNearlyEqual(Out.Pos[2].X + 120.0, Out.Pos[1].X - Params.DataGap, 1e-3));
    }

    // Two events: the second one's logic keeps RegionGap clear of the first's, never in among it.
    {
        FProblem Two;
        Two.Shapes = {Event(200.0f), Exec(200.0f, 44.0f, 1), Pure(1), Pill(), Event(200.0f), Exec(200.0f, 44.0f)};
        Two.Links = {{0, 0, 1, 0, true}, {2, 0, 1, 0, false}, {3, 0, 2, 0, false}, {4, 0, 5, 0, true}};
        Two.Free.Init(true, 6);
        Two.Pos.Init(FVector2D::ZeroVector, 6);
        const FSolution Out = McpRuled::Solve(Two, Params);
        double FirstBottom = 0.0;
        for (int32 Node = 0; Node < 4; ++Node)
        {
            FirstBottom = FMath::Max(FirstBottom, Out.Pos[Node].Y + Two.Shapes[Node].Height);
        }
        TestTrue(TEXT("the second event's region starts RegionGap below the first's"),
                 FMath::Min(Out.Pos[4].Y, Out.Pos[5].Y) >= FirstBottom + Params.RegionGap - 1e-3);
    }

    // An insert between two nodes that stay (A -> new -> B -> C): B and C move right to make room, on their line;
    // a node of another region stays.
    {
        FProblem Insert;
        Insert.Shapes = {Exec(200.0f, 44.0f), Exec(200.0f, 44.0f), Exec(200.0f, 44.0f, 1), Exec(200.0f, 44.0f), Exec(200.0f, 44.0f), Pill()};
        Insert.Links = {{0, 0, 3, 0, true}, {3, 0, 1, 0, true}, {1, 0, 2, 0, true}, {5, 0, 2, 0, false}};
        Insert.Free = {false, false, false, true, false, false};
        Insert.Pos = {FVector2D(0.0, 0.0), FVector2D(296.0, 0.0), FVector2D(592.0, 0.0), FVector2D::ZeroVector, FVector2D(3000.0, 0.0),
                      FVector2D(150.0, 150.0)};
        const FSolution Out = McpRuled::Solve(Insert, Params);
        TestEqual(TEXT("the new node right after A"), Out.Pos[3].X, 296.0, 1e-3);
        TestEqual(TEXT("level with A"), Out.Pos[3].Y, 0.0, 1e-3);
        TestEqual(TEXT("B moved right to make room"), Out.Pos[1].X, 296.0 + 200.0 + Params.ExecGap, 1e-3);
        TestEqual(TEXT("C moved with it"), Out.Pos[2].X, 592.0 + 296.0, 1e-3);
        TestTrue(TEXT("A and the other region stay"), Out.Pos[0].IsZero() && Out.Pos[4].Equals(FVector2D(3000.0, 0.0)));
        TestEqual(TEXT("C's input, left of C but right of A, moves with C"), Out.Pos[5].X, 150.0 + 296.0, 1e-3);
    }

    // A chain hung off an event that stays, with three lone events of their own regions under it where the chain's
    // data goes: the chain keeps the event's white line and those events move down, in order, out of its way.
    {
        FProblem Ghosts;
        Ghosts.Shapes = {Event(200.0f), Exec(200.0f, 44.0f, 1), Pure(1), Pill(), Event(200.0f), Event(200.0f), Event(200.0f)};
        Ghosts.Links = {{0, 0, 1, 0, true}, {2, 0, 1, 0, false}, {3, 0, 2, 0, false}};
        Ghosts.Free = {false, true, true, true, false, false, false};
        Ghosts.Pos = {FVector2D(0.0, -144.0), FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector,
                      FVector2D(0.0, 0.0), FVector2D(0.0, 208.0), FVector2D(0.0, 416.0)};
        const FSolution Out = McpRuled::Solve(Ghosts, Params);
        TestEqual(TEXT("the chain keeps the event's white line"), Out.Pos[1].Y + 44.0, -144.0 + 44.0, 1e-3);
        TestTrue(TEXT("the event it hangs off stays"), Out.Pos[0].Equals(FVector2D(0.0, -144.0)));
        TestTrue(TEXT("the events in the way moved down"), Out.Pos[4].Y > 0.0);
        TestEqual(TEXT("keeping their spacing"), Out.Pos[5].Y - Out.Pos[4].Y, 208.0, 1e-3);
        TestEqual(TEXT("all three"), Out.Pos[6].Y - Out.Pos[5].Y, 208.0, 1e-3);
        TestTrue(TEXT("and their column"), Out.Pos[4].X == 0.0 && Out.Pos[5].X == 0.0 && Out.Pos[6].X == 0.0);
        bool bClear = true;
        for (int32 Mine = 1; Mine < 4; ++Mine)
        {
            const FBox2D Box(Out.Pos[Mine], Out.Pos[Mine] + FVector2D(Ghosts.Shapes[Mine].Width, Ghosts.Shapes[Mine].Height));
            const FBox2D Ghost(Out.Pos[4], Out.Pos[4] + FVector2D(Ghosts.Shapes[4].Width, Ghosts.Shapes[4].Height));
            bClear &= !Box.ExpandBy(Params.RegionGap - 1.0).Intersect(Ghost);
        }
        TestTrue(TEXT("the chain's data keeps RegionGap from them"), bClear);
    }

    // An insert (A -> new -> B -> C) in a region where A's Sequence also runs a second row (D -> E): B and C make room,
    // the second row stays where it is.
    {
        FProblem Side;
        Side.Shapes = {Exec(176.0f, 44.0f, 0, 2), Exec(200.0f, 44.0f), Exec(200.0f, 44.0f), Exec(200.0f, 44.0f), Exec(200.0f, 44.0f),
                       Exec(200.0f, 44.0f), Exec(200.0f, 44.0f)};
        // 0 Sequence, 1 A, 2 B, 3 C, 4 D, 5 E, 6 new.
        Side.Links = {{0, 0, 1, 0, true}, {0, 1, 4, 0, true}, {4, 0, 5, 0, true}, {1, 0, 6, 0, true}, {6, 0, 2, 0, true}, {2, 0, 3, 0, true}};
        Side.Free = {false, false, false, false, false, false, true};
        Side.Pos = {FVector2D(-300.0, 0.0), FVector2D(0.0, 0.0), FVector2D(296.0, 0.0), FVector2D(592.0, 0.0), FVector2D(0.0, 300.0),
                    FVector2D(500.0, 300.0), FVector2D::ZeroVector};
        const FSolution Out = McpRuled::Solve(Side, Params);
        TestTrue(TEXT("the new node right after A, on its line"), Out.Pos[6].Equals(FVector2D(296.0, 0.0), 1e-3));
        TestEqual(TEXT("B made room"), Out.Pos[2].X, 296.0 + 200.0 + Params.ExecGap, 1e-3);
        TestEqual(TEXT("C with it"), Out.Pos[3].X, 592.0 + 296.0, 1e-3);
        TestTrue(TEXT("the Sequence's second row did not move"), Out.Pos[4].Equals(FVector2D(0.0, 300.0)) && Out.Pos[5].Equals(FVector2D(500.0, 300.0)));
    }

    // An insert whose data, under the row, would land on a row of the same region just below: the new node keeps A's
    // line and that lower row moves down instead, keeping its column.
    {
        FProblem Dense;
        Dense.Shapes = {Exec(200.0f, 44.0f, 0, 2), Exec(200.0f, 44.0f), Exec(200.0f, 44.0f, 1), Pure(1), Pill(), Exec(200.0f, 44.0f)};
        // 0 A (two exec outputs), 1 B, 2 new, 3 and 4 its data, 5 D on A's second output.
        Dense.Links = {{0, 0, 2, 0, true}, {2, 0, 1, 0, true}, {3, 0, 2, 0, false}, {4, 0, 3, 0, false}, {0, 1, 5, 0, true}};
        Dense.Free = {false, false, true, true, true, false};
        Dense.Pos = {FVector2D(0.0, 0.0), FVector2D(500.0, 0.0), FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector,
                     FVector2D(100.0, 140.0)};
        const FSolution Out = McpRuled::Solve(Dense, Params);
        TestEqual(TEXT("the new node keeps A's line"), Out.Pos[2].Y, 0.0, 1e-3);
        TestEqual(TEXT("right after A"), Out.Pos[2].X, 296.0, 1e-3);
        TestTrue(TEXT("the lower row moved down"), Out.Pos[5].Y > 140.0);
        TestEqual(TEXT("keeping its column"), Out.Pos[5].X, 100.0, 1e-3);
        bool bClear = true;
        const FBox2D Lower(Out.Pos[5], Out.Pos[5] + FVector2D(200.0, Dense.Shapes[5].Height));
        for (int32 Mine = 2; Mine < 5; ++Mine)
        {
            const FBox2D Box(Out.Pos[Mine], Out.Pos[Mine] + FVector2D(Dense.Shapes[Mine].Width, Dense.Shapes[Mine].Height));
            bClear &= !Box.ExpandBy(Params.NodePad - 1.0).Intersect(Lower);
        }
        TestTrue(TEXT("nothing of the insert overlaps it"), bClear);

        McpRuled::FParams Arrange;
        Arrange.bAllowMovingExisting = false;
        const FSolution Fixed = McpRuled::Solve(Dense, Arrange);
        TestTrue(TEXT("arrange keeps all unlisted nodes fixed"),
                 Fixed.Pos[0] == Dense.Pos[0] && Fixed.Pos[1] == Dense.Pos[1] && Fixed.Pos[5] == Dense.Pos[5]);
    }

    // A connected output need not be level with its own node's input (e.g. Branch False).
    {
        FProblem Chain;
        Chain.Shapes = {Event(200.0f), Exec(200.0f, 44.0f, 0, 2), Exec(200.0f, 60.0f), Exec(200.0f, 44.0f)};
        Chain.Shapes[1].ExecOut[1] = 76.0f;
        Chain.Links = {{0, 0, 1, 0, true}, {1, 1, 2, 0, true}, {2, 0, 3, 0, true}};
        Chain.Free.Init(true, 4);
        Chain.Pos.Init(FVector2D::ZeroVector, 4);
        const FSolution Out = McpRuled::Solve(Chain, Params);
        TestEqual(TEXT("the receiver matches the connected False pin"), Out.Pos[2].Y + 60.0, Out.Pos[1].Y + 76.0, 1e-3);
        TestEqual(TEXT("the next edge inherits that row height"), Out.Pos[3].Y + 44.0, Out.Pos[2].Y + 60.0, 1e-3);
    }

    // Ten 300-wide nodes with rows at most 1500 wide: broken twice, each break two reroutes between the rows.
    {
        FProblem Long;
        for (int32 Node = 0; Node < 10; ++Node)
        {
            Long.Shapes.Add(Node == 0 ? Event(300.0f) : Exec(300.0f, 44.0f));
            if (Node > 0)
            {
                Long.Links.Add({Node - 1, 0, Node, 0, true});
            }
        }
        Long.Free.Init(true, 10);
        Long.Pos.Init(FVector2D::ZeroVector, 10);
        McpRuled::FParams Narrow;
        Narrow.MaxRowWidth = 1500.0f;
        const FSolution Out = McpRuled::Solve(Long, Narrow);
        TestEqual(TEXT("two breaks"), Out.Breaks.Num(), 2);
        TestEqual(TEXT("four nodes in the first row"), Out.Pos[3].Y, Out.Pos[0].Y, 1e-3);
        TestTrue(TEXT("the fifth starts the second row, under the first"), Out.Pos[4].Y > Out.Pos[3].Y + 67.0 && FMath::IsNearlyEqual(Out.Pos[4].X, Out.Pos[0].X));
        if (Out.Breaks.Num() > 0)
        {
            const McpRuled::FRowBreak& First = Out.Breaks[0];
            TestTrue(TEXT("reroute A right of the row it leaves"), First.A.X > Out.Pos[3].X + 300.0);
            TestTrue(TEXT("reroute B left of the row it enters"), First.B.X < Out.Pos[4].X);
            TestTrue(TEXT("both in the gap between the rows"), First.A.Y == First.B.Y && First.A.Y > Out.Pos[3].Y + 67.0 && First.A.Y < Out.Pos[4].Y);
        }
    }
    // A loop's terminal completion must not sit to the left of its already placed body.
    {
        FProblem Loop;
        FShape Terminal = Exec(180.0f, 44.0f, 1, 0);
        Loop.Shapes = {Event(180.0f), Exec(240.0f, 44.0f, 0, 2), Exec(260.0f, 44.0f),
                       Exec(260.0f, 44.0f), Terminal};
        Loop.Links = {{0, 0, 1, 0, true}, {1, 0, 2, 0, true}, {2, 0, 3, 0, true}, {1, 1, 4, 0, true}};
        Loop.Free.Init(true, 5);
        Loop.Pos.Init(FVector2D::ZeroVector, 5);
        const FSolution Out = McpRuled::Solve(Loop, Params);
        TestTrue(TEXT("terminal completion is right of the loop body, not back inside it"),
            Out.Pos[4].X >= Out.Pos[3].X + Loop.Shapes[3].Width + Params.ExecGap - 1.0f);
        TestTrue(TEXT("terminal is below its execution body, leaving a bottom completion lane"),
            Out.Pos[4].Y >= Out.Pos[3].Y + Loop.Shapes[3].Height + Params.RowGap - 1.0f);
        TestEqual(TEXT("completion has an explicit two-point route"), Out.Breaks.Num(), 1);

    }
    // A calculation reading a loop Index must not be tucked under the loop, to its left.
    {
        FProblem IndexFlow;
        FShape LoopShape = Exec(240.0f, 44.0f);
        LoopShape.DataOut.Add(96.0f);
        IndexFlow.Shapes = {Event(180.0f), LoopShape, Exec(180.0f, 44.0f, 1), Pure(1), Pure(1)};
        IndexFlow.Links = {{0, 0, 1, 0, true}, {1, 0, 2, 0, true}, {1, 0, 3, 0, false}, {3, 0, 4, 0, false}, {4, 0, 2, 0, false}};
        IndexFlow.Free.Init(true, 5);
        IndexFlow.Pos.Init(FVector2D::ZeroVector, 5);
        const FSolution Out = McpRuled::Solve(IndexFlow, Params);
        TestTrue(TEXT("Index calculation follows its exec producer left to right"),
            Out.Pos[3].X >= Out.Pos[1].X + LoopShape.Width + Params.DataGap - 1.0f);
    }
    // Partial arrangement keeps the loop fixed but must still respect the origin of its Index value.
    {
        FProblem FixedIndex;
        FShape LoopShape = Exec(240.0f, 44.0f);
        LoopShape.DataOut.Add(96.0f);
        FixedIndex.Shapes = {LoopShape, Exec(180.0f, 44.0f, 1), Pure(1), Pure(1)};
        FixedIndex.Links = {{0, 0, 1, 0, true}, {0, 0, 2, 0, false}, {2, 0, 3, 0, false}, {3, 0, 1, 0, false}};
        FixedIndex.Free = {false, true, true, true};
        FixedIndex.Pos.Init(FVector2D::ZeroVector, 4);
        FixedIndex.Pos[0] = FVector2D(1000.0, 0.0);
        McpRuled::FParams FixedParams;
        FixedParams.bAllowMovingExisting = false;
        const FSolution Out = McpRuled::Solve(FixedIndex, FixedParams);
        TestTrue(TEXT("unselected Index producer stays fixed"), Out.Pos[0] == FixedIndex.Pos[0]);
        TestTrue(TEXT("Index computation follows its fixed producer"),
            Out.Pos[2].X >= 1000.0 + LoopShape.Width + FixedParams.DataGap - 1.0f);
    }
    // An early exit shares a result with a loop in a later lower row (the distance-sort fixture).
    {
        FProblem Early;
        FShape Return = Exec(180.0f, 44.0f, 0, 0);
        Early.Shapes = {Event(180.0f), Exec(180.0f, 44.0f, 0, 2), Exec(240.0f, 44.0f, 0, 2),
                        Exec(240.0f, 44.0f), Exec(240.0f, 44.0f), Return};
        Early.Links = {{0,0,1,0,true},{1,0,2,0,true},{1,1,5,0,true},{2,0,3,0,true},{2,1,4,0,true},{4,0,5,0,true}};
        Early.Free.Init(true, 6);
        Early.Pos.Init(FVector2D::ZeroVector, 6);
        const FSolution Out = McpRuled::Solve(Early, Params);
        for (int32 Other = 0; Other < 5; ++Other)
        {
            TestTrue(TEXT("shared early-exit return clears every later body row"),
                Out.Pos[5].Y >= Out.Pos[Other].Y + Early.Shapes[Other].Height + Params.RowGap - 1.0f);
        }
    }
    // Pure DAG: a shared pure producer read at two different depths sits to the left of BOTH readers
    // (no backward pure-to-pure wire), and nothing overhangs left of the fixed entry node.
    {
        FProblem PureDag;
        // 0: Fixed FunctionEntry at (0, 0)
        // 1: ReturnNode (2 data inputs: 0 = shallow consumer, 1 = deeper chain)
        // 2: Shallow consumer (depth 1 from Return) reading shared node 5
        // 3: Deep outer consumer (depth 1 from Return) reading node 4
        // 4: Deep inner consumer (depth 2 from Return) reading shared node 5
        // 5: Shared pure producer (read by both 2 and 4)
        // 6: Variable pill feeding shared node 5
        FShape Return = Exec(180.0f, 44.0f, 2, 0);
        PureDag.Shapes = {Event(180.0f), Return, Pure(1), Pure(1), Pure(1), Pure(1), Pill()};
        PureDag.Links = {
            {0, 0, 1, 0, true},
            {2, 0, 1, 0, false},
            {3, 0, 1, 1, false},
            {4, 0, 3, 0, false},
            {5, 0, 2, 0, false},
            {5, 0, 4, 0, false},
            {6, 0, 5, 0, false},
        };
        PureDag.Free = {false, true, true, true, true, true, true};
        PureDag.Pos.Init(FVector2D::ZeroVector, 7);
        const FSolution Out = McpRuled::Solve(PureDag, Params);
        TestTrue(TEXT("shared pure node sits left of its shallow reader"),
            Out.Pos[5].X + PureDag.Shapes[5].Width + Params.DataGap <= Out.Pos[2].X + 1.0f);
        TestTrue(TEXT("shared pure node sits left of its deeper reader (no backward wire)"),
            Out.Pos[5].X + PureDag.Shapes[5].Width + Params.DataGap <= Out.Pos[4].X + 1.0f);
        for (int32 Node = 0; Node < 7; ++Node)
        {
            TestTrue(TEXT("no pure node overhangs left of the fixed entry"),
                Out.Pos[Node].X >= Out.Pos[0].X - 1.0f);
        }
        bool bNoOverlap = true;
        for (int32 A = 0; A < 7; ++A)
        {
            const FBox2D BoxA(Out.Pos[A], Out.Pos[A] + FVector2D(PureDag.Shapes[A].Width, PureDag.Shapes[A].Height));
            for (int32 B = 0; B < A; ++B)
            {
                const FBox2D BoxB(Out.Pos[B], Out.Pos[B] + FVector2D(PureDag.Shapes[B].Width, PureDag.Shapes[B].Height));
                bNoOverlap &= !(BoxA.Min.X < BoxB.Max.X && BoxB.Min.X < BoxA.Max.X && BoxA.Min.Y < BoxB.Max.Y && BoxB.Min.Y < BoxA.Max.Y);
            }
        }
        TestTrue(TEXT("pure DAG layout has zero overlaps"), bNoOverlap);
    }
    // Asymmetric 3-input pure node (deep Option0, shallow Option1, leaf Index pill):
    // leaf Index sits compactly below Option1 rather than mirroring Option0's huge height as empty space.
    {
        FProblem Asym;
        // 0: Fixed Select-like 3-input pure consumer at (1000, 0)
        // 1: Option0 (Pure(2)) with 2 tall child pure nodes (4, 5)
        // 2: Option1 (Pure(1)) with 1 leaf pill (6)
        // 3: Index (leaf Pill)
        Asym.Shapes = {Pure(3), Pure(2), Pure(1), Pill(), Pure(3), Pure(3), Pill()};
        Asym.Links = {
            {1, 0, 0, 0, false}, {2, 0, 0, 1, false}, {3, 0, 0, 2, false},
            {4, 0, 1, 0, false}, {5, 0, 1, 1, false},
            {6, 0, 2, 0, false},
        };
        Asym.Free = {false, true, true, true, true, true, true};
        Asym.Pos.Init(FVector2D::ZeroVector, 7);
        Asym.Pos[0] = FVector2D(1000.0, 0.0);
        const FSolution Out = McpRuled::Solve(Asym, Params);
        const double Gap12 = Out.Pos[3].Y - (Out.Pos[2].Y + Asym.Shapes[2].Height);
        TestTrue(TEXT("leaf Index sits below Option1 without overlapping"), Gap12 >= Params.InputGap - 1.0);
        TestTrue(TEXT("leaf Index does not inherit Option0's giant empty vertical gap"), Gap12 < 100.0);
    }
    // Cohesive event placement: a rewritten/expanded event with a RowBreak and a secondary Branch pushes a wide
    // lower event down instead of splitting across it or dropping beneath it.
    {
        FProblem Cohesive;
        // 0: Fixed EventA at (0, 0)
        // 1..5: Free EventA chain (1 has Branch False -> 6; row breaks before 4 under Narrow.MaxRowWidth)
        // 7..9: Fixed wide EventB at Y=260 spanning X=0..3000 (mimics UpdateStoneShake sitting directly below)
        Cohesive.Shapes = {
            Event(200.0f),
            Exec(300.0f, 44.0f, 0, 2), Exec(300.0f, 44.0f), Exec(300.0f, 44.0f),
            Exec(300.0f, 44.0f), Exec(300.0f, 44.0f),
            Exec(300.0f, 44.0f),
            Event(200.0f), Exec(1200.0f, 44.0f), Exec(1200.0f, 44.0f),
        };
        Cohesive.Links = {
            {0, 0, 1, 0, true}, {1, 0, 2, 0, true}, {2, 0, 3, 0, true},
            {3, 0, 4, 0, true}, {4, 0, 5, 0, true},
            {1, 1, 6, 0, true},
            {7, 0, 8, 0, true}, {8, 0, 9, 0, true},
        };
        Cohesive.Free = {false, true, true, true, true, true, true, false, false, false};
        Cohesive.Pos.Init(FVector2D::ZeroVector, 10);
        Cohesive.Pos[0] = FVector2D(0.0, 0.0);
        Cohesive.Pos[7] = FVector2D(0.0, 260.0);
        Cohesive.Pos[8] = FVector2D(300.0, 260.0);
        Cohesive.Pos[9] = FVector2D(1600.0, 260.0);
        McpRuled::FParams Narrow;
        Narrow.MaxRowWidth = 1100.0f;
        Narrow.bPreferSlideBeforePush = true;
        const FSolution Out = McpRuled::Solve(Cohesive, Narrow);
        TestEqual(TEXT("cohesive rewrite keeps Row 1 on EventA's white line"), Out.Pos[1].Y, 0.0, 1e-3);
        TestTrue(TEXT("EventA broke onto a second row"), Out.Breaks.Num() >= 1 && Out.Pos[4].Y > Out.Pos[1].Y);
        double EventAMaxY = 0.0;
        for (int32 Node = 0; Node <= 6; ++Node)
        {
            EventAMaxY = FMath::Max(EventAMaxY, Out.Pos[Node].Y + Cohesive.Shapes[Node].Height);
        }
        const double EventBMinY = FMath::Min3(Out.Pos[7].Y, Out.Pos[8].Y, Out.Pos[9].Y);
        TestTrue(TEXT("EventA stays wholly above wide EventB (no sandwiching)"),
            EventBMinY >= EventAMaxY + Narrow.RegionGap - 1.0);
        TestEqual(TEXT("EventB moved rigidly as one region"), Out.Pos[8].Y - Out.Pos[7].Y, 0.0, 1e-3);
        TestEqual(TEXT("EventB tail moved rigidly as one region"), Out.Pos[9].Y - Out.Pos[7].Y, 0.0, 1e-3);
    }
    // Upper region slightly too close above EventA: EventA's body nudges past the upper region, then pushes
    // wide EventB below it down instead of cascading below EventB.
    {
        FProblem Sandwich;
        // 0: Fixed UpperEvent at (0, -140) spanning X=0..2500 (bottom around -73; RegionGap reaches +55)
        // 1: Fixed UpperBody at (300, -140)
        // 2: Fixed EventA at (0, 0)
        // 3: Free EventA body
        // 4..5: Fixed WideEventB at (0, 220) spanning X=0..2500 (height 600)
        FShape TallBlock = Exec(2000.0f, 44.0f);
        TallBlock.Height = 600.0f;
        Sandwich.Shapes = {Event(200.0f), Exec(2000.0f, 44.0f), Event(200.0f), Exec(300.0f, 44.0f), Event(200.0f), TallBlock};
        Sandwich.Links = {{0, 0, 1, 0, true}, {2, 0, 3, 0, true}, {4, 0, 5, 0, true}};
        Sandwich.Free = {false, false, false, true, false, false};
        Sandwich.Pos = {FVector2D(0.0, -140.0), FVector2D(300.0, -140.0), FVector2D(0.0, 0.0),
                        FVector2D::ZeroVector, FVector2D(0.0, 220.0), FVector2D(300.0, 220.0)};
        McpRuled::FParams RewriteParams;
        RewriteParams.bPreferSlideBeforePush = true;
        const FSolution Out = McpRuled::Solve(Sandwich, RewriteParams);
        TestTrue(TEXT("EventA body stays near EventA instead of cascading below tall EventB"),
            Out.Pos[3].Y < 220.0);
        TestTrue(TEXT("EventB was pushed below EventA's body"),
            Out.Pos[4].Y >= Out.Pos[3].Y + Sandwich.Shapes[3].Height + RewriteParams.RegionGap - 1.0);
    }
    // Inserting a Branch with a new False arm between two fixed exec nodes (A -> new Branch(True->B, False->new False)):
    // Branch must sit between A and B (shifting B right), while False drops to its own row below instead of hijacking Row 1.
    {
        FProblem InsertBranch;
        // 0: Fixed A at (0, 0)
        // 1: Fixed B at (296, 0)
        // 2: Free Branch (0=True -> B, 1=False -> 3)
        // 3: Free FalseCall
        // 4: Free AfterB (wired from B -> 4)
        InsertBranch.Shapes = {Exec(200.0f, 44.0f), Exec(200.0f, 44.0f), Exec(176.0f, 44.0f, 0, 2),
                               Exec(200.0f, 44.0f), Exec(200.0f, 44.0f)};
        InsertBranch.Links = {{0, 0, 2, 0, true}, {2, 0, 1, 0, true}, {2, 1, 3, 0, true}, {1, 0, 4, 0, true}};
        InsertBranch.Free = {false, false, true, true, true};
        InsertBranch.Pos = {FVector2D(0.0, 0.0), FVector2D(296.0, 0.0), FVector2D::ZeroVector, FVector2D::ZeroVector, FVector2D::ZeroVector};
        const FSolution Out = McpRuled::Solve(InsertBranch, Params);
        TestEqual(TEXT("inserted Branch sits directly right of A"), Out.Pos[2].X, 296.0, 1e-3);
        TestEqual(TEXT("inserted Branch stays level with A"), Out.Pos[2].Y, 0.0, 1e-3);
        TestTrue(TEXT("fixed B shifted right past inserted Branch"), Out.Pos[1].X >= Out.Pos[2].X + 176.0 + Params.ExecGap - 1.0);
        TestTrue(TEXT("False arm dropped below shifted B instead of sitting beside Branch"),
            Out.Pos[3].Y >= Out.Pos[1].Y + InsertBranch.Shapes[1].Height + Params.RowGap - 1.0);
        TestTrue(TEXT("AfterB sits right of shifted B"), Out.Pos[4].X >= Out.Pos[1].X + 200.0 + Params.ExecGap - 1.0);
    }
    // Shared pure node across multiple exec rows: placed at median Y of its consumers (not pinned to top row)
    // and left of its leftmost consumer.
    {
        FProblem SharedPureProb;
        // 0: Event
        // 1: Branch (1 input, 2 exec outs: True -> 2, False -> 3)
        // 2: TrueCall (1 input)
        // 3: FalseBranch (2 exec outs: True -> 4, False -> 5)
        // 4: LowerCallA (1 input)
        // 5: LowerCallB (1 input)
        // 6: SharedPure (0 inputs, 1 output) feeding 2 (top row), 4 (lower), and 5 (lower)
        FShape TallTopCall = Exec(200.0f, 44.0f, 1, 1);
        TallTopCall.Height = 700.0f;
        SharedPureProb.Shapes = {
            Event(200.0f),
            Exec(180.0f, 44.0f, 0, 2),
            TallTopCall,
            Exec(180.0f, 44.0f, 0, 2),
            Exec(200.0f, 44.0f, 1, 1),
            Exec(200.0f, 44.0f, 1, 1),
            Pure(0)
        };
        SharedPureProb.Links = {
            {0, 0, 1, 0, true},
            {1, 0, 2, 0, true},
            {1, 1, 3, 0, true},
            {3, 0, 4, 0, true},
            {3, 1, 5, 0, true},
            {6, 0, 2, 0, false},
            {6, 0, 4, 0, false},
            {6, 0, 5, 0, false}
        };
        SharedPureProb.Free = {true, true, true, true, true, true, true};
        SharedPureProb.Pos.Init(FVector2D::ZeroVector, 7);
        const FSolution Out = McpRuled::Solve(SharedPureProb, Params);
        const double MinConsumerX = FMath::Min3(Out.Pos[2].X, Out.Pos[4].X, Out.Pos[5].X);
        TestTrue(TEXT("shared pure node sits left of its leftmost consumer"),
            Out.Pos[6].X + SharedPureProb.Shapes[6].Width + Params.DataGap <= MinConsumerX + 1.0);
        TestTrue(TEXT("shared pure node is placed near lower median consumers instead of pinned to top row"),
            Out.Pos[6].Y > Out.Pos[2].Y + 50.0);
        TestEqual(TEXT("default layout avoids unsolicited data reroutes"), Out.Breaks.Num(), 0);
        McpRuled::FParams RouteDataParams = Params;
        RouteDataParams.bRouteLongDataEdges = true;
        const FSolution RoutedOut = McpRuled::Solve(SharedPureProb, RouteDataParams);
        for (const auto& Route : RoutedOut.Breaks)
        {
            const auto& Edge = SharedPureProb.Links[Route.Link];
            if (Edge.bExec) { continue; }
            const auto& Src = SharedPureProb.Shapes[Edge.From];
            const auto& Dst = SharedPureProb.Shapes[Edge.To];
            const McpWireGeometry::FWire Direct(
                RoutedOut.Pos[Edge.From] + FVector2D(Src.Width, Src.DataOut[Edge.FromPin]),
                RoutedOut.Pos[Edge.To] + FVector2D(0, Dst.DataIn[Edge.ToPin]));
            bool bBlocked = false;
            for (int32 I = 0; I < SharedPureProb.Shapes.Num(); ++I)
            {
                if (I == Edge.From || I == Edge.To) { continue; }
                const auto& Shape = SharedPureProb.Shapes[I];
                bBlocked |= Direct.Crosses(FBox2D(RoutedOut.Pos[I], RoutedOut.Pos[I] + FVector2D(Shape.Width, Shape.Height)));
            }
            TestTrue(TEXT("A fanout bypass requires a real blocker"), bBlocked);
        }
    }
    {
        FProblem Fan;
        Fan.Shapes = {Pure(0)};
        Fan.Free = {false};
        Fan.Pos = {FVector2D(0, 1200)};
        for (int32 I = 1; I <= 4; ++I)
        {
            Fan.Shapes.Add(Exec(160, 100, 1, 1));
            Fan.Free.Add(false);
            Fan.Pos.Add(FVector2D(1500, I * 200));
            Fan.Links.Add(FLink{0, 0, I, 0, false});
            Fan.Links.Last().bWasAutoRouted = true;
        }
        auto Opt = Params;
        Opt.bRouteLongDataEdges = true;
        TestEqual(TEXT("Clear four-way fanout removes redundant taps"), McpRuled::Solve(Fan, Opt).Breaks.Num(), 0);
    }
    // Inline insert with left-side pure data inputs between two fixed nodes (FixedEvent -> NewCall(with 2 pure inputs) -> FixedAfter):
    // NewCall must stay level on the exec line (pushing Want.X right so its pure inputs clear FixedEvent) instead of dropping down.
    {
        FProblem InsertWithData;
        // 0: Fixed Event at (0, 0)
        // 1: Fixed After at (296, 0)
        // 2: Free Call with 2 data inputs
        // 3: Free Pure getter 1 feeding Call pin 0
        // 4: Free Pure getter 2 feeding Call pin 1
        FShape EventShape = Event(120.0f);
        FShape CallShape = Exec(220.0f, 44.0f, 2, 1);
        FShape AfterShape = Exec(200.0f, 44.0f, 0, 1);
        InsertWithData.Shapes = {EventShape, AfterShape, CallShape, Pure(0), Pure(0)};
        InsertWithData.Links = {
            {0, 0, 2, 0, true},
            {2, 0, 1, 0, true},
            {3, 0, 2, 0, false},
            {4, 0, 2, 1, false}
        };
        InsertWithData.Free = {false, false, true, true, true};
        InsertWithData.Pos = {
            FVector2D(0.0, 0.0),
            FVector2D(296.0, 0.0),
            FVector2D::ZeroVector,
            FVector2D::ZeroVector,
            FVector2D::ZeroVector
        };
        const FSolution Out = McpRuled::Solve(InsertWithData, Params);
        const double EventLine = Out.Pos[0].Y + EventShape.ExecOut[0];
        const double CallLine = Out.Pos[2].Y + CallShape.ExecIn;
        const double AfterLine = Out.Pos[1].Y + AfterShape.ExecIn;
        TestEqual(TEXT("inserted node with pure inputs stays level with fixed upstream event"), CallLine, EventLine, 1e-3);
        TestEqual(TEXT("fixed downstream node stays level with upstream event"), AfterLine, EventLine, 1e-3);
        TestTrue(TEXT("inserted pure input 1 clears fixed upstream event horizontally"),
            Out.Pos[3].X >= Out.Pos[0].X + EventShape.Width + Params.DataGap - 1.0);
        TestTrue(TEXT("fixed downstream node shifted right clear of inserted call"),
            Out.Pos[1].X >= Out.Pos[2].X + CallShape.Width + Params.ExecGap - 1.0);
    }
    // Inline insert before a fixed downstream node that owns a fixed left-side pure getter (FixedA -> NewSet -> FixedB(with FixedGetter)):
    // MakeRoom must shift both FixedB and FixedGetter far enough right that FixedGetter clears NewSet, keeping NewSet level on the exec line.
    {
        FProblem InsertBeforeGetter;
        // 0: Fixed A at (0, 0)
        // 1: Fixed B at (420, 0) with 1 data input
        // 2: Fixed Getter at (220, 44) feeding B's data input 0 (sits right of A, left of B)
        // 3: Free Set inserted between A and B
        FShape ShapeA = Exec(160.0f, 44.0f, 0, 1);
        FShape ShapeB = Exec(200.0f, 44.0f, 1, 1);
        FShape ShapeGetter = Pure(0);
        FShape ShapeSet = Exec(120.0f, 44.0f, 0, 1);
        InsertBeforeGetter.Shapes = {ShapeA, ShapeB, ShapeGetter, ShapeSet};
        InsertBeforeGetter.Links = {
            {0, 0, 3, 0, true},
            {3, 0, 1, 0, true},
            {2, 0, 1, 0, false}
        };
        InsertBeforeGetter.Free = {false, false, false, true};
        InsertBeforeGetter.Pos = {
            FVector2D(0.0, 0.0),
            FVector2D(420.0, 0.0),
            FVector2D(220.0, 44.0),
            FVector2D::ZeroVector
        };
        const FSolution Out = McpRuled::Solve(InsertBeforeGetter, Params);
        TestEqual(TEXT("inserted node before downstream getter stays level with A"), Out.Pos[3].Y, Out.Pos[0].Y, 1e-3);
        TestTrue(TEXT("downstream fixed getter shifted right clear of inserted node"),
            Out.Pos[2].X >= Out.Pos[3].X + ShapeSet.Width + Params.DataGap - 1.0);
        TestTrue(TEXT("downstream fixed B shifted right clear of inserted node"),
            Out.Pos[1].X >= Out.Pos[3].X + ShapeSet.Width + Params.ExecGap - 1.0);
    }
    // Cast-chain fallback diamond merge (Event -> CastA(Success -> DoOnce, Failed -> CastB(Success -> DoOnce)) -> Spawn):
    // DoOnce must be deferred until CastB is placed, sitting right of BOTH CastA and CastB on CastA's horizontal line
    // with zero backward_exec reroute loops.
    {
        FProblem CastDiamond;
        // 0: Event
        // 1: CastA (2 exec outs: 0=Success -> DoOnce, 1=CastFailed -> CastB)
        // 2: CastB (2 exec outs: 0=Success -> DoOnce, 1=CastFailed)
        // 3: DoOnce (merge target, 1 exec out -> Spawn)
        // 4: Spawn
        CastDiamond.Shapes = {
            Event(160.0f),
            Exec(240.0f, 44.0f, 1, 2),
            Exec(240.0f, 44.0f, 1, 2),
            Exec(180.0f, 44.0f, 0, 1),
            Exec(240.0f, 44.0f, 0, 1)
        };
        CastDiamond.Links = {
            {0, 0, 1, 0, true},
            {1, 0, 3, 0, true},
            {1, 1, 2, 0, true},
            {2, 0, 3, 0, true},
            {3, 0, 4, 0, true}
        };
        CastDiamond.Free.Init(true, 5);
        CastDiamond.Pos.Init(FVector2D::ZeroVector, 5);
        const FSolution Out = McpRuled::Solve(CastDiamond, Params);
        TestTrue(TEXT("CastB drops below CastA"),
            Out.Pos[2].Y >= Out.Pos[1].Y + CastDiamond.Shapes[1].Height + Params.RowGap - 1.0);
        TestTrue(TEXT("diamond merge DoOnce sits right of CastB (no backward exec wire)"),
            Out.Pos[3].X >= Out.Pos[2].X + CastDiamond.Shapes[2].Width + Params.ExecGap - 1.0);
        TestEqual(TEXT("diamond merge DoOnce stays level with primary CastA line"),
            Out.Pos[3].Y, Out.Pos[1].Y, 1e-3);
        TestEqual(TEXT("diamond merge produces zero backward_exec reroute loops"),
            Out.Breaks.Num(), 0);
        TestTrue(TEXT("Spawn follows DoOnce horizontally"),
            Out.Pos[4].X >= Out.Pos[3].X + CastDiamond.Shapes[3].Width + Params.ExecGap - 1.0 &&
            FMath::IsNearlyEqual(Out.Pos[4].Y, Out.Pos[3].Y, 1e-3));
    }
    // Secondary branch (bSide) with a fixed lower own-region block below the primary branch:
    // the secondary branch must sit right below the primary branch and push the fixed lower block down,
    // rather than dropping 1,000+ units below the entire lower block.
    {
        FProblem SidePush;
        // 0: Fixed Event (0, 0)
        // 1: Free Branch (2 exec outs: 0=True -> 2, 1=False -> 3)
        // 2: Free FixedPick (primary branch)
        // 3: Free RandomPick (secondary branch)
        // 4: Fixed LowerBlock (same region via Event's second exec pin, sitting at (300, 320), tall 800px)
        FShape EventTwoOut = Event(160.0f);
        EventTwoOut.ExecOut.Add(64.0f);
        FShape TallLower = Exec(260.0f, 800.0f, 0, 1);
        SidePush.Shapes = {
            EventTwoOut,
            Exec(180.0f, 96.0f, 0, 2),
            Exec(220.0f, 96.0f, 0, 1),
            Exec(220.0f, 96.0f, 0, 1),
            TallLower
        };
        SidePush.Links = {
            {0, 0, 1, 0, true},
            {0, 1, 4, 0, true},
            {1, 0, 2, 0, true},
            {1, 1, 3, 0, true}
        };
        SidePush.Free = {false, true, true, true, false};
        SidePush.Pos = {
            FVector2D(0.0, 0.0),
            FVector2D::ZeroVector,
            FVector2D::ZeroVector,
            FVector2D::ZeroVector,
            FVector2D(520.0, 220.0)
        };
        const FSolution Out = McpRuled::Solve(SidePush, Params);
        TestTrue(TEXT("secondary branch stays right below primary branch instead of dropping below tall lower block"),
            Out.Pos[3].Y > Out.Pos[2].Y && Out.Pos[3].Y < 500.0);
        TestTrue(TEXT("fixed lower own-region block shifted down clear of secondary branch"),
            Out.Pos[4].Y >= Out.Pos[3].Y + SidePush.Shapes[3].Height + Params.LaneGap - 1.0);
    }
    // Long forward data wire blocked horizontally by an intermediate node gets corridor-routed when bRouteLongDataEdges is enabled.
    {
        FProblem BlockedData;
        // 0: Fixed source pure node at (0, 0)
        // 1: Fixed blocking node at (400, -40) directly on the line from 0 to 2
        // 2: Free consumer pure node at (900, 0)
        FShape Src = Pure(0);
        FShape Blocker = Exec(240.0f, 160.0f, 0, 1);
        FShape Dst = Pure(1);
        BlockedData.Shapes = {Src, Blocker, Dst};
        BlockedData.Links = {
            {0, 0, 2, 0, false}
        };
        BlockedData.Free = {false, false, false};
        // Mark 0 free? Keep 0 and 1 fixed, 2 fixed? RouteLongDataEdges requires at least one end free; mark 2 free?
        // Actually place 0 and 2 fixed except 0 free? Better: keep 0,1,2 placed via a fixed exec chain with 2 free on a fixed exec reader!
        // Simplest: 0=FixedPure(0,0), 1=FixedBlocker(400,-40), 2=FixedExecReader(900,0) with 0 fixed and 2 fixed? No, mark 0 free? If 0 is free, PlaceValue moves 0 beside 2!
        // Instead: 0=FreeSourceExec(0,0) -> 1=FreeBlockerExec(400,0) -> 2=FreeDestExec(800,0) and data wire 0 -> 2 (crosses 1!).
        BlockedData.Shapes = {
            Exec(200.0f, 120.0f, 0, 1),
            Exec(500.0f, 140.0f, 0, 1),
            Exec(200.0f, 120.0f, 1, 1)
        };
        BlockedData.Shapes[0].DataOut = {80.0f};
        BlockedData.Shapes[2].DataIn = {80.0f};
        BlockedData.Links = {
            {0, 0, 1, 0, true},
            {1, 0, 2, 0, true},
            {0, 0, 2, 0, false}
        };
        BlockedData.Free = {true, true, true};
        BlockedData.Pos.Init(FVector2D::ZeroVector, 3);
        McpRuled::FParams RouteDataParams = Params;
        RouteDataParams.bRouteLongDataEdges = true;
        const FSolution RoutedOut = McpRuled::Solve(BlockedData, RouteDataParams);
        TestTrue(TEXT("long node-crossing forward data wire (>600) gets corridor reroute breaks"),
            RoutedOut.Breaks.Num() >= 1);
    }
    // Short forward data wire (<=600) crossing a nearby node should bypass it.
    {
        FProblem ShortCross;
        ShortCross.Shapes = {
            Exec(200.0f, 120.0f, 0, 1),
            Exec(180.0f, 140.0f, 0, 1),
            Exec(200.0f, 120.0f, 1, 1)
        };
        ShortCross.Shapes[0].DataOut = {80.0f};
        ShortCross.Shapes[2].DataIn = {80.0f};
        ShortCross.Links = {
            {0, 0, 1, 0, true},
            {1, 0, 2, 0, true},
            {0, 0, 2, 0, false}
        };
        ShortCross.Free = {true, true, true};
        ShortCross.Pos.Init(FVector2D::ZeroVector, 3);
        McpRuled::FParams RouteDataParams = Params;
        RouteDataParams.bRouteLongDataEdges = true;
        const FSolution RoutedOut = McpRuled::Solve(ShortCross, RouteDataParams);
        TestTrue(TEXT("blocked short wire gets a bypass"),
            RoutedOut.Breaks.ContainsByPredicate([](const McpRuled::FRowBreak& R) { return R.Link == 2; }));
        ShortCross.Links[2].To = 1;
        ShortCross.Shapes[1].DataIn = {80.0f};
        TestEqual(TEXT("clear short wire stays direct"), McpRuled::Solve(ShortCross, RouteDataParams).Breaks.Num(), 0);
    }
    // RowBreakTailGrace: a row that crosses MaxRowWidth with only a short 3-node tail (within 30% / 1800 grace)
    // must stay straight on the same row instead of wrapping a 3-node orphan back to X=0.
    {
        FProblem ShortTail;
        // 15 nodes of width 320 + gap 96 = 416 each -> 14 nodes = ~5824, plus 3 trailing Add nodes (width 180 + gap 96 = 276 each = 828 total).
        for (int32 i = 0; i < 14; ++i)
        {
            ShortTail.Shapes.Add(i == 0 ? Event(200.0f) : Exec(320.0f, 64.0f));
        }
        for (int32 i = 0; i < 3; ++i)
        {
            ShortTail.Shapes.Add(Exec(180.0f, 64.0f));
        }
        for (int32 i = 0; i + 1 < ShortTail.Shapes.Num(); ++i)
        {
            ShortTail.Links.Add({i, 0, i + 1, 0, true});
        }
        ShortTail.Free.Init(true, ShortTail.Shapes.Num());
        ShortTail.Pos.Init(FVector2D::ZeroVector, ShortTail.Shapes.Num());
        const FSolution Out = McpRuled::Solve(ShortTail, Params);
        TestEqual(TEXT("short 3-node trailing tail does not wrap onto a new row"), Out.Breaks.Num(), 0);
        TestEqual(TEXT("last trailing node stays level with the row"), Out.Pos.Last().Y, Out.Pos[1].Y, 1e-3);
    }
    // Flexible RowBreak: a 6-node compact trailing Add/Set tail within the 40% finish-row allowance stays
    // on the same row instead of being rigidly wrapped by a 5-node count cap.
    {
        FProblem SixNodeTail;
        for (int32 i = 0; i < 14; ++i)
        {
            SixNodeTail.Shapes.Add(i == 0 ? Event(200.0f) : Exec(320.0f, 64.0f));
        }
        for (int32 i = 0; i < 6; ++i)
        {
            SixNodeTail.Shapes.Add(Exec(180.0f, 64.0f));
        }
        for (int32 i = 0; i + 1 < SixNodeTail.Shapes.Num(); ++i)
        {
            SixNodeTail.Links.Add({i, 0, i + 1, 0, true});
        }
        SixNodeTail.Free.Init(true, SixNodeTail.Shapes.Num());
        SixNodeTail.Pos.Init(FVector2D::ZeroVector, SixNodeTail.Shapes.Num());
        const FSolution Out = McpRuled::Solve(SixNodeTail, Params);
        TestEqual(TEXT("6-node compact finishing tail stays on the same row"), Out.Breaks.Num(), 0);
        TestEqual(TEXT("last node of 6-node tail stays level with row"), Out.Pos.Last().Y, Out.Pos[1].Y, 1e-3);
    }
    // Unobstructed nearby forward data wire (~850px, 0 node crossings) stays direct (0 reroute knots)
    // even when bRouteLongDataEdges is enabled.
    {
        FProblem ClearData;
        FShape Src = Pure(0);
        FShape Dst = Exec(200.0f, 120.0f, 1, 1);
        ClearData.Shapes = {Src, Dst};
        ClearData.Links = {{0, 0, 1, 0, false}};
        ClearData.Free = {false, false};
        // Mark 1 free? Use fixed Src at (0, 220) and fixed Dst at (900, 0) with bWasAutoRouted=true so RouteLongDataEdges evaluates it.
        ClearData.Links[0].bWasAutoRouted = true;
        ClearData.Pos = {FVector2D(0.0, 220.0), FVector2D(900.0, 0.0)};
        McpRuled::FParams RouteDataParams = Params;
        RouteDataParams.bRouteLongDataEdges = true;
        const FSolution RoutedOut = McpRuled::Solve(ClearData, RouteDataParams);
        TestEqual(TEXT("unobstructed ~850px forward data wire stays direct with 0 reroute knots"),
            RoutedOut.Breaks.Num(), 0);
    }
    // Case 02-7/02-8: single-entry early-exit ReturnNode stays close to its owning Branch/IsValid
    // with 0 reroute knots and never emits same-X vertical double-knot pairs (A.X == B.X).
    {
        FProblem EarlyExit;
        // 0: Entry, 1: IsValid (DataIn=1, ExecOut=2), 2: MainStep (DataIn=1, ExecOut=1),
        // 3: MainReturn (DataIn=1, ExecOut=0), 4: EarlyReturn (DataIn=0, ExecOut=0)
        FShape Entry = Event(180.0f);
        FShape IsValid = Exec(180.0f, 44.0f, 1, 2);
        FShape MainStep = Exec(220.0f, 44.0f, 1, 1);
        FShape MainRet = Exec(160.0f, 44.0f, 1, 0);
        FShape EarlyRet = Exec(160.0f, 44.0f, 0, 0);
        EarlyExit.Shapes = {Entry, IsValid, MainStep, MainRet, EarlyRet};
        EarlyExit.Links = {
            {0, 0, 1, 0, true},
            {1, 0, 2, 0, true},
            {2, 0, 3, 0, true},
            {1, 1, 4, 0, true},
        };
        EarlyExit.Free.Init(true, 5);
        EarlyExit.Pos.Init(FVector2D::ZeroVector, 5);
        const FSolution Out = McpRuled::Solve(EarlyExit, Params);
        TestEqual(TEXT("simple early-exit return stays direct with 0 reroute knots"), Out.Breaks.Num(), 0);
        TestTrue(TEXT("early-exit return stays near IsValid instead of flung past MainReturn"),
            Out.Pos[4].X < Out.Pos[3].X);
        for (const McpRuled::FRowBreak& Br : Out.Breaks)
        {
            if (!Br.bSingleKnot)
            {
                TestFalse(TEXT("no same-X vertical double-knot pair"),
                    FMath::IsNearlyEqual(Br.A.X, Br.B.X, 1.0) && FMath::Abs(Br.A.Y - Br.B.Y) > 1.0);
            }
        }
    }
    // Case 03 / 05: ForLoop -> Index+1 -> SharedPure(GetLocation) -> Lerp/Distance -> AddBox/SetExtent
    // reserves horizontal corridor space so the shared pure subtree flows strictly forward (dx >= 0).
    {
        FProblem LoopShared;
        // 0: Entry, 1: ForLoop (exec out + 1 data out), 2: AddBox (exec + 1 data in), 3: SetExtent (exec + 1 data in)
        // 4: Index+1 (pure, 1 in, 1 out), 5: GetLoc (shared pure, 1 in, 1 out), 6: Lerp (pure, 1 in, 1 out), 7: Distance (pure, 1 in, 1 out)
        FShape Entry = Event(180.0f);
        FShape ForLoop = Exec(180.0f, 112.0f, 2, 0);
        ForLoop.DataOut = {72.0f};
        FShape AddBox = Exec(220.0f, 112.0f, 1, 1);
        FShape SetExtent = Exec(200.0f, 96.0f, 1, 1);
        FShape AddOne = Pure(1);
        FShape GetLoc = Pure(1);
        GetLoc.Width = 240.0f;
        FShape Lerp = Pure(1);
        FShape Distance = Pure(1);
        LoopShared.Shapes = {Entry, ForLoop, AddBox, SetExtent, AddOne, GetLoc, Lerp, Distance};
        LoopShared.Links = {
            {0, 0, 1, 0, true},
            {1, 0, 2, 0, true},
            {2, 0, 3, 0, true},
            {1, 0, 4, 0, false}, // ForLoop.Index -> Index+1
            {4, 0, 5, 0, false}, // Index+1 -> GetLoc
            {5, 0, 6, 0, false}, // GetLoc -> Lerp
            {5, 0, 7, 0, false}, // GetLoc -> Distance
            {6, 0, 2, 0, false}, // Lerp -> AddBox
            {7, 0, 3, 0, false}, // Distance -> SetExtent
        };
        LoopShared.Free.Init(true, 8);
        LoopShared.Pos.Init(FVector2D::ZeroVector, 8);
        McpRuled::FParams CorridorParams = Params;
        CorridorParams.bRouteLongDataEdges = true;
        const FSolution Out = McpRuled::Solve(LoopShared, CorridorParams);
        TestTrue(TEXT("Index+1 sits to the right of ForLoop"),
            Out.Pos[4].X >= Out.Pos[1].X + LoopShared.Shapes[1].Width);
        TestTrue(TEXT("GetLoc sits to the right of Index+1"),
            Out.Pos[5].X >= Out.Pos[4].X + LoopShared.Shapes[4].Width);
        TestTrue(TEXT("GetLoc feeds Lerp forward without backward cross-column wire"),
            Out.Pos[6].X >= Out.Pos[5].X + LoopShared.Shapes[5].Width);
        TestTrue(TEXT("GetLoc feeds Distance forward without backward cross-column wire"),
            Out.Pos[7].X >= Out.Pos[5].X + LoopShared.Shapes[5].Width);
    }
    return true;
}
#endif
