// Copyright (c) 2026 yuki-is-taka. UE port of ruccho/BitonicPixelSorter (MIT). See LICENSE.
//
// BitonicPixelSorter.LineMap.Permutation: drives the real MetaPass + SortPass through
// AddBitonicPixelSortPasses on a 2560x1440 texture whose every texel is unique, with the threshold
// window covering everything, and checks the output is an exact permutation of the input. The
// digital-line map (lineTexel in the .usf) must tile the view exactly; if two adjacent lines land
// on the same texel, some texel has no writer and shows stale pool memory.
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "BitonicPixelSorterRenderer.h"

#include "RHI.h"
#include "RHICommandList.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "HAL/PlatformProcess.h"

namespace BitonicPixelSorterLineMapTest
{
	constexpr int32 Width = 2560;
	constexpr int32 Height = 1440;
	// A missing barrier in the sort loses a handful of texels on some runs only: with the old shader, four sweeps were clean in
	// two runs of three. More sweeps make a miss less likely, never impossible.
	constexpr int32 Sweeps = 16;

	struct FAngleResult
	{
		int32 Angle = 0;
		int32 Sweep = 0;
		int64 InvalidTexels = 0;   // (R,G) does not name an existing source texel
		int64 DuplicateTexels = 0; // a source texel that appears more than once in the output
		int64 MissingTexels = 0;   // a source texel that appears nowhere in the output
		int64 MovedTexels = 0;     // texels that hold another source texel (0: the pass did not run, e.g. it bailed out)
		bool bRan = false;
	};

	// Runs on the render thread. Builds the source once, then sorts and reads back once per angle.
	void RunAngles(FRHICommandListImmediate& RHICmdList, const TArray<int32>& Angles, TArray<FAngleResult>& OutResults)
	{
		// R = x, G = y (exact in float), B = sort key kept inside [0,1] (R and G are saturated by the shader's key
		// selector, so the sort key must be B), A = 1.
		TArray<FVector4f> SrcPixels;
		SrcPixels.SetNumUninitialized(Width * Height);
		for (int32 Y = 0; Y < Height; ++Y)
		{
			for (int32 X = 0; X < Width; ++X)
			{
				const uint32 Hash = (uint32)(X * 7919 + Y * 104729) % 997u;
				SrcPixels[Y * Width + X] = FVector4f((float)X, (float)Y, 0.25f + 0.5f * (float)Hash / 997.0f, 1.0f);
			}
		}

		const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("BitonicPixelSorter.Test.Src"), Width, Height, PF_A32B32G32R32F)
			.SetFlags(ETextureCreateFlags::ShaderResource)
			.SetInitialState(ERHIAccess::SRVMask);
		FTextureRHIRef SrcRHI = RHICmdList.CreateTexture(Desc);
		const FUpdateTextureRegion2D Region(0, 0, 0, 0, Width, Height);
		RHICmdList.UpdateTexture2D(SrcRHI, 0, Region, Width * sizeof(FVector4f), (const uint8*)SrcPixels.GetData());

		for (int32 Angle : Angles)
		{
			FAngleResult& Result = OutResults.AddDefaulted_GetRef();
			Result.Angle = Angle;

			FBitonicPixelSorterParams Params;
			Params.Angle = (float)Angle;
			Params.bAscending = true;
			Params.ThresholdMin = 0.0f;
			Params.ThresholdMax = 1.0f;
			Params.Strength = 1.0f;
			Params.SortKey = 6; // B

			FRHIGPUTextureReadback Readback(TEXT("BitonicPixelSorter.Test.Readback"));
			{
				FRDGBuilder GraphBuilder(RHICmdList);
				FRDGTextureRef Src = RegisterExternalTexture(GraphBuilder, SrcRHI, TEXT("BitonicPixelSorter.Test.Src"));
				FRDGTextureRef Out = AddBitonicPixelSortPasses(GraphBuilder, GMaxRHIFeatureLevel, Src, FIntRect(0, 0, Width, Height), Params);
				AddEnqueueCopyPass(GraphBuilder, &Readback, Out);
				GraphBuilder.Execute();
			}
			RHICmdList.SubmitAndBlockUntilGPUIdle();
			while (!Readback.IsReady())
			{
				FPlatformProcess::SleepNoStats(0.001f);
			}

			int32 RowPitchInPixels = 0;
			const FVector4f* Data = (const FVector4f*)Readback.Lock(RowPitchInPixels);
			TBitArray<> Seen(false, Width * Height);
			for (int32 Y = 0; Y < Height; ++Y)
			{
				for (int32 X = 0; X < Width; ++X)
				{
					const FVector4f& P = Data[(int64)Y * RowPitchInPixels + X];
					const int32 SX = (int32)P.X;
					const int32 SY = (int32)P.Y;
					if ((float)SX != P.X || (float)SY != P.Y || SX < 0 || SX >= Width || SY < 0 || SY >= Height)
					{
						++Result.InvalidTexels;
						continue;
					}
					if (SX != X || SY != Y)
					{
						++Result.MovedTexels;
					}
					FBitReference Bit = Seen[SY * Width + SX];
					if (Bit)
					{
						++Result.DuplicateTexels;
					}
					Bit = true;
				}
			}
			Readback.Unlock();
			Result.MissingTexels = (int64)Width * Height - Seen.CountSetBits();
			Result.bRan = true;
		}

		SrcRHI.SafeRelease();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBitonicPixelSorterLineMapPermutationTest, "BitonicPixelSorter.LineMap.Permutation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FBitonicPixelSorterLineMapPermutationTest::RunTest(const FString& Parameters)
{
	using namespace BitonicPixelSorterLineMapTest;

	if (!GDynamicRHI || GUsingNullRHI)
	{
		AddWarning(TEXT("No real RHI (null RHI); the GPU permutation test was skipped."));
		return true;
	}

	TArray<int32> Angles;
	for (int32 Angle = 0; Angle < 180; ++Angle)
	{
		Angles.Add(Angle);
	}

	TArray<FAngleResult> Results;
	for (int32 Sweep = 0; Sweep < Sweeps; ++Sweep)
	{
		TArray<FAngleResult> SweepResults;
		ENQUEUE_RENDER_COMMAND(BitonicPixelSorterLineMapTest)([&Angles, &SweepResults](FRHICommandListImmediate& RHICmdList)
		{
			RunAngles(RHICmdList, Angles, SweepResults);
		});
		FlushRenderingCommands();
		for (FAngleResult& R : SweepResults)
		{
			R.Sweep = Sweep;
		}
		Results.Append(SweepResults);
	}

	int32 FailingAngles = 0;
	FString FailingList;
	for (const FAngleResult& R : Results)
	{
		// An unchanged image is a permutation too: a pass that bailed out (the wide path's scratch budget) must not pass.
		if (!R.bRan || R.MovedTexels == 0 || R.InvalidTexels != 0 || R.DuplicateTexels != 0 || R.MissingTexels != 0)
		{
			++FailingAngles;
			FailingList += FString::Printf(TEXT(" %d(moved %lld inv %lld dup %lld miss %lld, sweep %d)"), R.Angle, R.MovedTexels, R.InvalidTexels, R.DuplicateTexels, R.MissingTexels, R.Sweep);
		}
	}

	for (const FAngleResult& R : Results)
	{
		if (R.Angle == 60 || R.Angle == 120) // once per sweep
		{
			TestTrue(*FString::Printf(TEXT("Angle %d, sweep %d, is an exact permutation that moved texels (moved %lld inv %lld dup %lld miss %lld)"),
				R.Angle, R.Sweep, R.MovedTexels, R.InvalidTexels, R.DuplicateTexels, R.MissingTexels),
				R.bRan && R.MovedTexels > 0 && R.InvalidTexels == 0 && R.DuplicateTexels == 0 && R.MissingTexels == 0);
		}
	}
	TestEqual(*FString::Printf(TEXT("Integer angles 0..179, %d sweeps: sorts that are not an exact permutation (of %d):%s"), Sweeps, Results.Num(), *FailingList),
		FailingAngles, 0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
