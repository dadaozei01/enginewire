#pragma once

#include "CoreMinimal.h"
#include "GraphEditorSettings.h"

// Standard output-to-input wire at 1:1 graph zoom. Custom drawing policies may differ.
namespace McpWireGeometry
{
class FWire
{
public:
    FWire(FVector2D Start, FVector2D End)
    {
        const FVector2f Tangent = GetDefault<UGraphEditorSettings>()->ComputeSplineTangent(
            FVector2f(Start), FVector2f(End));
        const FVector2D Handle = FVector2D(Tangent) / 3.0;
        Points.Add(Start);
        Subdivide(Start, Start + Handle, End - Handle, End, 0);
        Bounds = FBox2D(Start, Start);
        for (const FVector2D& P : Points) { Bounds += P; }
    }

    double MaxX() const { return Bounds.Max.X; }

    bool Crosses(const FBox2D& Raw) const
    {
        if (!Bounds.Intersect(Raw) || Raw.GetSize().X <= 16 || Raw.GetSize().Y <= 16) { return false; }
        const FBox2D Box = Raw.ExpandBy(-6.0);
        for (int32 I = 1; I < Points.Num(); ++I)
        {
            if (SegmentIntersectsBox(Points[I-1], Points[I], Box)) { return true; }
        }
        return false;
    }

private:
    TArray<FVector2D, TInlineAllocator<33>> Points;
    FBox2D Bounds;

    static double DistanceSquared(FVector2D P, FVector2D A, FVector2D B)
    {
        const FVector2D D = B - A;
        const double T = FMath::Clamp(((P-A) | D) / FMath::Max(D.SizeSquared(), 1.e-12), 0.0, 1.0);
        return (P-A-D*T).SizeSquared();
    }

    void Subdivide(FVector2D A, FVector2D B, FVector2D C, FVector2D D, int32 Depth)
    {
        // Distance to the finite chord also detects collinear folds on backward wires.
        if (Depth >= 7 || (DistanceSquared(B, A, D) <= 0.25 &&
                           DistanceSquared(C, A, D) <= 0.25))
        {
            Points.Add(D);
            return;
        }
        const FVector2D AB = (A+B)*0.5, BC = (B+C)*0.5, CD = (C+D)*0.5;
        const FVector2D L = (AB+BC)*0.5, R = (BC+CD)*0.5, M = (L+R)*0.5;
        Subdivide(A, AB, L, M, Depth+1);
        Subdivide(M, R, CD, D, Depth+1);
    }

    static bool SegmentIntersectsBox(const FVector2D& P0, const FVector2D& P1, const FBox2D& Box)
    {
        const FVector2D D = P1 - P0;
        double TMin = 0.0;
        double TMax = 1.0;
        const auto ClipAxis = [&](double Origin, double Delta, double MinB, double MaxB) -> bool
        {
            if (FMath::Abs(Delta) < 1e-6)
            {
                return Origin >= MinB && Origin <= MaxB;
            }
            double T0 = (MinB - Origin) / Delta;
            double T1 = (MaxB - Origin) / Delta;
            if (T0 > T1)
            {
                Swap(T0, T1);
            }
            TMin = FMath::Max(TMin, T0);
            TMax = FMath::Min(TMax, T1);
            return TMin <= TMax;
        };
        return ClipAxis(P0.X, D.X, Box.Min.X, Box.Max.X) && ClipAxis(P0.Y, D.Y, Box.Min.Y, Box.Max.Y);
    }

};
}
