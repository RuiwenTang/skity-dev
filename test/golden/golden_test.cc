// Copyright 2021 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <iostream>

#include "common/golden_test_env.hpp"

namespace {

// Add shared cases as they are validated on the software backend.
constexpr char kSoftwareGoldenFilter[] =
    "BlendModeGolden.Screen:"
    "BlendModeGolden.Modulate:"
    "BlendModeGolden.Overlay:BlendModeGolden.Darken:"
    "BlendModeGolden.Lighten:BlendModeGolden.ColorDodge:"
    "BlendModeGolden.ColorBurn:BlendModeGolden.HardLight:"
    "BlendModeGolden.SoftLight:BlendModeGolden.Difference:"
    "BlendModeGolden.Exclusion:BlendModeGolden.Multiply:"
    "BlendModeGolden.Hue:BlendModeGolden.Saturation:"
    "BlendModeGolden.Color:BlendModeGolden.Luminosity:"
    "BlendModeGolden.Screen:BlendModeGolden.AdvancedBlendModeGrid:"
    "ColorSpaceGolden.DisplayP3TargetDecodeBaseline:"
    "ColorSpaceGolden.P3TargetSpaceImagePassthrough:"
    "ColorSpaceGolden.P3TargetSpacePaintColor:"
    "ColorSpaceGolden.P3TargetSpaceResolvesSRGBPaintColor:"
    "ColorSpaceGolden.LinearTargetFoldsEncode:"
    "ColorSpaceGolden.Gamma22TargetParametricEncode:"
    "ColorSpaceGolden.P3TargetGradientStopsResolve:"
    "ColorSpaceGolden.P3TargetAlphaCompositingAndReadbackRoundTrip:"
    "ColorSpaceGolden.P3DeclaredStopsPassThroughOnP3Target:"
    "ColorSpaceGolden.AdobeRGBTargetPassthroughAndPaint:"
    "ColorSpaceGolden.AdobeRGBTargetResolvesSRGBImage:"
    "ColorSpaceDropShadowGPU.DeclaredShadowMatchesImageOnSRGBTarget:"
    "ColorSpaceDropShadowGPU.LegacyShadowRidesIntoP3Target:"
    "ShapeGolden.DrawEmptyPath:ShapeGolden.DrawDegenerateCubic:"
    "ShapeGolden.StrokeMiterLimit:ShapeGolden.WindingContours:"
    "ShapeGolden.EvenOddContours:SimpleShapeGolden.DrawFilledRect:"
    "SimpleShapeGolden.DrawStrokeRect:"
    "ShapeGolden.CanonicalEdgesExact:"
    "ShapeGolden.LargeStrokeWidth:ShapeGolden.TinyStrokeWidth:"
    "ShapeGolden.ScaledTinyStrokeWidth:ShapeGolden.TileBoundaryCrossings:"
    "ShapeGolden.ConcaveAndSelfIntersecting:ShapeGolden.Curves:"
    "SimpleShapeGolden.DrawStrokeRectWithJoins:"
    "SimpleShapeGolden.PlusWithPartialCoverage:"
    "SimpleShapeGolden.DrawDRRect:SimpleShapeGolden.DrawDRRect2:"
    "SimpleShapeGolden.DrawStrokeRRectBlending:"
    "SimpleShapeGolden.DrawFilledRRect:SimpleShapeGolden.DrawStrokeRRect2:"
    "RecorderGolden.DisplayListCullRectSetResetMatrix:"
    "RecorderGolden.DisplayListCullRectDisconnectedHits:"
    "RecorderGolden.DisplayListCullRectSaveLayerBlend:"
    "RecorderGolden.DisplayListCullRectClipRRectDifference:"
    "RecorderGolden.DisplayListCullRectConcatNestedSave:"
    "ClipGolden.ClipPathDifference:ClipGolden.ClipRRect:"
    "ClipGolden.ClipRRectDifference:"
    "ClipGolden.ClipRect:ClipGolden.ClipPath:"
    "ShapeGolden.CatHeadPath:ShapeGolden.DrawCheck:"
    "ShapeGolden.DrawCheck2:ShapeGolden.StrokeJoinAndCap:"
    "ShapeGolden.PathTransformFillType:ShapeGolden.SaveLayerIsolation:"
    "SimpleShapeGolden.DrawStrokeRRect:SimpleShapeGolden."
    "DrawStrokeRRectWithScale:"
    "SimpleShapeGolden.DrawStrokeRRectWithSkew:"
    "SimpleShapeGolden.DrawStrokeRRectWithRotate:"
    "SimpleShapeGolden.DrawYinAndYang:"
    "SKP_Golden.Tiger:"
    "SaveLayerGolden.FailedSaveLayerPreservesMatrix:"
    "SaveLayerGolden.TwoCircle:SaveLayerGolden.ThreeCircle:"
    "SaveLayerGolden.PerspectiveZ0Plane:"
    "ColorFilterGolden.SRGBToLinearGamma_Translucent:"
    "ColorFilterGolden.LinearToSRGBGamma_Translucent:"
    "ColorSpaceGolden.DisplayP3AndLinearSRGBDecode:"
    "RecorderGolden.DisplayListCullRectClipPathTransform:"
    "GradientGolden.LinearGradientFallbackTileMode:"
    "GradientGolden.RadialGradientFallbackTileMode:"
    "GradientGolden.LinearGradientTileMode:GradientGolden.RadialGradient:"
    "GradientGolden.RadialGradient2:GradientGolden.TwoPointConicalGradient_*:"
    "GradientGolden.FallbackPathAndRRect:"
    "GradientGolden.RadialGradientFlags:"
    "GradientGolden.LinearGradientWithColorStops:"
    "GradientGolden.SweepGradient:"
    "GradientGolden.GradientLocalCoordinates:"
    "GradientGolden.ImageShaderLocalCoordinates:"
    "ImageGolden.ShaderTileModesLinear:"
    "ImageGolden.ShaderTileModesNearest:"
    "ImageGolden.NearestPaintColorFilter:"
    "ImageGolden.MipmapMinifyCheckerboard:"
    "ImageFilterGolden.Matrix_translate_50_50:"
    "ImageFilterGolden.RotateMatrix_10_deg_50_50:"
    "ImageFilterGolden.ComposeBlurMatrix:"
    "SaveLayerGolden.TwoCircleWithTranslate:"
    "ImageFilterGolden.BlurFilter_0_5:"
    "ImageFilterGolden.BlurFilter_10_0:ImageFilterGolden.BlurFilter_10_10:"
    "ImageFilterGolden.BlurFilter_10_5:"
    "ImageFilterGolden.BlurFilter_10_5_Perspective:"
    "ImageFilterGolden.DropShadow_0_0_10_10:"
    "ShapeGolden.ScaledBlurMaskFilter:"
    "ImageFilterGolden.DropShadow_0_0_10_10:"
    "ImageFilterGolden.DropShadow_10_n10_0_0:"
    "ImageFilterGolden.DropShadow_10_n10_5_5:"
    "ImageFilterGolden.Matrix_translate_50_50:"
    "ImageFilterGolden.RotateMatrix_10_deg_50_50:"
    "ImageFilterGolden.ComposeBlurMatrix:"
    "ImageFilterGolden.LocalMatrixColorFilter:"
    "InitialColorClearGolden.RetainedFrames:"
    "RecorderGolden.DisplayListCullRectClipDrawPaint:"
    "RecorderGolden.DisplayListCullRectClipRestoreToCount:"
    "RecorderGolden.DisplayListSaveLayerSetResetMatrix:"
    "SaveLayerGolden.ResetMatrixDrawColorFillsLayer:"
    "SoftwareTextGolden.PositionedGlyphs:SoftwareTextGolden.ClipRect:"
    "TextGolden.BlobRunPositions";

}  // namespace

#ifdef SKITY_GOLDEN_GUI
namespace skity {
namespace testing {

::testing::Environment* CreateDiffEnv();

}
}  // namespace skity

#endif

int main(int argc, char* argv[]) {
  using skity::testing::Backend;
  Backend backend = Backend::kMetal;

  for (int i = 1; i + 1 < argc; ++i) {
    if (strcmp(argv[i], "--backend") != 0) {
      continue;
    }
    const char* name = argv[i + 1];
    if (strcmp(name, "gl") == 0) {
      backend = Backend::kGL;
    } else if (strcmp(name, "vulkan") == 0) {
      backend = Backend::kVulkan;
    } else if (strcmp(name, "metal") == 0) {
      backend = Backend::kMetal;
    } else if (strcmp(name, "software") == 0) {
      backend = Backend::kSoftware;
    }
    break;
  }

  const bool software = backend == Backend::kSoftware;
  if (software && std::getenv("GTEST_FILTER") == nullptr) {
    // InitGoogleTest can still override the default with --gtest_filter.
    GTEST_FLAG_SET(filter, kSoftwareGoldenFilter);
  }
  testing::InitGoogleTest(&argc, argv);

  auto* env = skity::testing::GoldenTestEnv::CreateInstance(backend);
  if (env == nullptr) {
    std::cerr << "Failed to create golden test environment. Check that the "
                 "requested backend is enabled in CMake."
              << std::endl;
    return EXIT_FAILURE;
  }

  testing::AddGlobalTestEnvironment(env);

#ifdef SKITY_GOLDEN_GUI
  // GUI needs Metal compute pipeline to generate diff images
  if (!software) {
    testing::AddGlobalTestEnvironment(skity::testing::CreateDiffEnv());
  }
#endif

  return RUN_ALL_TESTS();
}
