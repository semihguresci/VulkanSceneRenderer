#include "Container/renderer/bim/BimDrawingExport.h"

#include <gtest/gtest.h>

#include <limits>

using container::renderer::BimDrawingExportLine;
using container::renderer::BimDrawingExportMode;
using container::renderer::BimDrawingExportProjection;
using container::renderer::BimDrawingExportRequest;
using container::renderer::ExportBimDrawingSvg;

TEST(BimDrawingExportTests, WritesSvgWithScaleViewAndLinework) {
  BimDrawingExportRequest request{};
  request.title = "Main floor";
  request.viewName = "Front elevation";
  request.paperWidthMm = 297.0f;
  request.paperHeightMm = 210.0f;
  request.modelUnitsPerPaperMm = 50.0f;
  request.lines.push_back(BimDrawingExportLine{
      .a = {0.0f, 0.0f, 0.0f},
      .b = {4.0f, 0.0f, 0.0f},
      .color = {0.0f, 0.0f, 0.0f},
      .lineWidthMm = 0.18f,
      .layer = "walls"});

  const std::string svg = ExportBimDrawingSvg(request);

  EXPECT_NE(svg.find("<svg"), std::string::npos);
  EXPECT_NE(svg.find("Main floor"), std::string::npos);
  EXPECT_NE(svg.find("Front elevation"), std::string::npos);
  EXPECT_NE(svg.find("data-layer=\"walls\""), std::string::npos);
  EXPECT_NE(svg.find("<line"), std::string::npos);
}

TEST(BimDrawingExportTests, EscapesXmlMetadataAndLayerNames) {
  BimDrawingExportRequest request{};
  request.title = "A&B <Main> \"Plan\"";
  request.viewName = "Front's & Section";
  request.lines.push_back(BimDrawingExportLine{
      .a = {0.0f, 0.0f, 0.0f},
      .b = {1.0f, 0.0f, 1.0f},
      .layer = "<walls&doors>"});

  const std::string svg = ExportBimDrawingSvg(request);

  EXPECT_NE(svg.find("A&amp;B &lt;Main&gt; &quot;Plan&quot;"),
            std::string::npos);
  EXPECT_NE(svg.find("Front&apos;s &amp; Section"), std::string::npos);
  EXPECT_NE(svg.find("data-layer=\"&lt;walls&amp;doors&gt;\""),
            std::string::npos);
}

TEST(BimDrawingExportTests, CentersXzProjectionOnPaper) {
  BimDrawingExportRequest request{};
  request.paperWidthMm = 100.0f;
  request.paperHeightMm = 80.0f;
  request.modelUnitsPerPaperMm = 2.0f;
  request.lines.push_back(BimDrawingExportLine{
      .a = {-4.0f, 0.0f, -6.0f},
      .b = {8.0f, 0.0f, 10.0f}});

  const std::string svg = ExportBimDrawingSvg(request);

  EXPECT_NE(svg.find("x1=\"48.000\""), std::string::npos);
  EXPECT_NE(svg.find("y1=\"43.000\""), std::string::npos);
  EXPECT_NE(svg.find("x2=\"54.000\""), std::string::npos);
  EXPECT_NE(svg.find("y2=\"35.000\""), std::string::npos);
}

TEST(BimDrawingExportTests, ClampsLineWidthToMinimum) {
  BimDrawingExportRequest request{};
  request.lines.push_back(BimDrawingExportLine{
      .a = {0.0f, 0.0f, 0.0f},
      .b = {1.0f, 0.0f, 1.0f},
      .lineWidthMm = 0.01f});

  const std::string svg = ExportBimDrawingSvg(request);

  EXPECT_NE(svg.find("stroke-width=\"0.050mm\""), std::string::npos);
}

TEST(BimDrawingExportTests, ClampsRgbColorComponents) {
  BimDrawingExportRequest request{};
  request.lines.push_back(BimDrawingExportLine{
      .a = {0.0f, 0.0f, 0.0f},
      .b = {1.0f, 0.0f, 1.0f},
      .color = {-0.25f, 0.5f, 1.5f}});

  const std::string svg = ExportBimDrawingSvg(request);

  EXPECT_NE(svg.find("stroke=\"rgb(0,128,255)\""), std::string::npos);
}

TEST(BimDrawingExportTests, RejectsEmptyPaperSize) {
  BimDrawingExportRequest request{};
  request.paperWidthMm = 0.0f;
  request.paperHeightMm = 210.0f;

  EXPECT_TRUE(ExportBimDrawingSvg(request).empty());
}

TEST(BimDrawingExportTests, RejectsNonPositivePaperHeight) {
  BimDrawingExportRequest request{};
  request.paperWidthMm = 297.0f;
  request.paperHeightMm = 0.0f;

  EXPECT_TRUE(ExportBimDrawingSvg(request).empty());
}

TEST(BimDrawingExportTests, RejectsNonPositiveScale) {
  BimDrawingExportRequest request{};
  request.paperWidthMm = 297.0f;
  request.paperHeightMm = 210.0f;
  request.modelUnitsPerPaperMm = 0.0f;

  EXPECT_TRUE(ExportBimDrawingSvg(request).empty());
}

TEST(BimDrawingExportTests, RejectsNonFinitePaperSizeAndScale) {
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();

  BimDrawingExportRequest request{};
  request.paperWidthMm = inf;
  EXPECT_TRUE(ExportBimDrawingSvg(request).empty());

  request = {};
  request.paperHeightMm = nan;
  EXPECT_TRUE(ExportBimDrawingSvg(request).empty());

  request = {};
  request.modelUnitsPerPaperMm = inf;
  EXPECT_TRUE(ExportBimDrawingSvg(request).empty());
}

TEST(BimDrawingExportTests, SanitizesNonFiniteLineValues) {
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();

  BimDrawingExportRequest request{};
  request.lines.push_back(BimDrawingExportLine{
      .a = {nan, 0.0f, inf},
      .b = {-inf, 0.0f, nan},
      .color = {nan, inf, -inf},
      .lineWidthMm = inf});

  const std::string svg = ExportBimDrawingSvg(request);

  EXPECT_NE(svg.find("<line"), std::string::npos);
  EXPECT_EQ(svg.find("nan"), std::string::npos);
  EXPECT_EQ(svg.find("inf"), std::string::npos);
  EXPECT_NE(svg.find("x1=\"148.500\""), std::string::npos);
  EXPECT_NE(svg.find("y1=\"105.000\""), std::string::npos);
  EXPECT_NE(svg.find("x2=\"148.500\""), std::string::npos);
  EXPECT_NE(svg.find("y2=\"105.000\""), std::string::npos);
  EXPECT_NE(svg.find("stroke=\"rgb(0,0,0)\""), std::string::npos);
  EXPECT_NE(svg.find("stroke-width=\"0.050mm\""), std::string::npos);
}

TEST(BimDrawingExportTests, SanitizesProjectionOverflowFromTinyScale) {
  BimDrawingExportRequest request{};
  request.modelUnitsPerPaperMm = std::numeric_limits<float>::min();
  request.lines.push_back(BimDrawingExportLine{
      .a = {std::numeric_limits<float>::max(), 0.0f,
            std::numeric_limits<float>::max()},
      .b = {-std::numeric_limits<float>::max(), 0.0f,
            -std::numeric_limits<float>::max()}});

  const std::string svg = ExportBimDrawingSvg(request);

  EXPECT_NE(svg.find("<line"), std::string::npos);
  EXPECT_EQ(svg.find("inf"), std::string::npos);
  EXPECT_EQ(svg.find("nan"), std::string::npos);
  EXPECT_NE(svg.find("x1=\"148.500\""), std::string::npos);
  EXPECT_NE(svg.find("y1=\"105.000\""), std::string::npos);
  EXPECT_NE(svg.find("x2=\"148.500\""), std::string::npos);
  EXPECT_NE(svg.find("y2=\"105.000\""), std::string::npos);
}

TEST(BimDrawingExportTests, ProjectsAVerticalEdgeAtPhysicalScaleOnlyInElevation) {
  BimDrawingExportRequest request{};
  request.viewName = "Front elevation";
  request.paperWidthMm = 100.0f;
  request.paperHeightMm = 120.0f;
  // The source units are centimetres. At 1:50 a 200-unit edge is 40 mm.
  request.projection = BimDrawingExportProjection{
      .mode = BimDrawingExportMode::Elevation,
      .up = {0.0, 1.0, 0.0},
      .metersPerModelUnit = 0.01,
      .scaleDenominator = 50.0};
  request.lines = {
      {.a = {-100.0, 0.0, 0.0}, .b = {-100.0, 200.0, 0.0}, .layer = "vertical"},
      {.a = {-100.0, 0.0, -100.0}, .b = {100.0, 0.0, 100.0}, .layer = "plan-edge"},
  };

  const auto elevation = ExportBimDrawingSvg(request);
  EXPECT_NE(elevation.find("width=\"100mm\" height=\"120mm\""), std::string::npos);
  EXPECT_NE(elevation.find("data-view=\"elevation\" data-scale-denominator=\"50\""), std::string::npos);
  EXPECT_NE(elevation.find("Front elevation at 1:50"), std::string::npos);
  EXPECT_NE(elevation.find("x1=\"30.000000\" y1=\"60.000000\" x2=\"30.000000\" y2=\"20.000000\""),
            std::string::npos);
  EXPECT_NE(elevation.find("stroke-width=\"0.180000\""), std::string::npos);

  request.viewName = "Plan";
  request.projection->mode = BimDrawingExportMode::Plan;
  request.projection->up = {0.0, 0.0, 1.0};
  const auto plan = ExportBimDrawingSvg(request);
  EXPECT_NE(plan.find("data-view=\"plan\""), std::string::npos);
  EXPECT_EQ(plan.find("data-layer=\"vertical\""), std::string::npos);
  EXPECT_NE(plan.find("x1=\"30.000000\" y1=\"80.000000\" x2=\"70.000000\" y2=\"40.000000\""),
            std::string::npos);
}

TEST(BimDrawingExportTests, ClipsTranslatedObliqueSectionLinesToTheSelectedSheet) {
  const glm::dvec3 origin{6500000.0, 20000000.0, -3500000.0};
  const glm::dvec3 right{0.6, 0.0, 0.8};
  const glm::dvec3 up{0.0, 1.0, 0.0};
  const auto point = [&](double x, double y) { return origin + x * right + y * up; };
  BimDrawingExportRequest request{};
  request.viewName = "Active section";
  request.paperWidthMm = 120.0f;
  request.paperHeightMm = 82.0f;
  request.projection = BimDrawingExportProjection{
      .mode = BimDrawingExportMode::Section,
      .origin = origin,
      .right = right,
      .up = up,
      .metersPerModelUnit = 1.0,
      .scaleDenominator = 50.0};
  request.lines = {
      {.a = point(-8.0, 1.5), .b = point(-1.0, 1.5), .layer = "left-jamb"},
      {.a = point(1.0, 1.5), .b = point(8.0, 1.5), .layer = "right-jamb"},
      {.a = point(0.0, -5.0), .b = point(0.0, 5.0), .layer = "crossing"},
      {.a = point(-20.0, 1.0), .b = point(-8.0, 1.0), .layer = "outside"},
  };

  const auto svg = ExportBimDrawingSvg(request);
  EXPECT_NE(svg.find("viewBox=\"0 0 120 82\" overflow=\"hidden\""), std::string::npos);
  EXPECT_NE(svg.find("data-view=\"section\""), std::string::npos);
  EXPECT_NE(svg.find("x1=\"0.000000\" y1=\"11.000000\" x2=\"40.000000\" y2=\"11.000000\""),
            std::string::npos);
  EXPECT_NE(svg.find("x1=\"80.000000\" y1=\"11.000000\" x2=\"120.000000\" y2=\"11.000000\""),
            std::string::npos);
  EXPECT_NE(svg.find("x1=\"60.000000\" y1=\"82.000000\" x2=\"60.000000\" y2=\"0.000000\""),
            std::string::npos);
  EXPECT_EQ(svg.find("data-layer=\"outside\""), std::string::npos);
}

TEST(BimDrawingExportTests, MetricSheetDimensionsRetainSmallNonzeroSizes) {
  BimDrawingExportRequest request{};
  request.paperWidthMm = 0.00025f;
  request.paperHeightMm = 2.0f;
  request.projection = BimDrawingExportProjection{
      .mode = BimDrawingExportMode::Elevation,
      .up = {0.0, 1.0, 0.0},
      .metersPerModelUnit = 1.0};
  request.lines = {{.a = {0.0, -0.02, 0.0}, .b = {0.0, 0.02, 0.0}}};

  const auto svg = ExportBimDrawingSvg(request);
  const auto dimension = svg.find("width=\"");
  ASSERT_NE(dimension, std::string::npos);
  EXPECT_FLOAT_EQ(std::stof(svg.substr(dimension + 7)), request.paperWidthMm);
  EXPECT_NE(svg.find("x1=\"0.000125\""), std::string::npos);
}

TEST(BimDrawingExportTests, ExplainsWhyAScaledDrawingCannotBeProduced) {
  BimDrawingExportRequest request{};
  request.projection.emplace();
  request.lines.push_back({.b = {1.0, 0.0, 0.0}});
  std::string diagnostic;

  EXPECT_TRUE(ExportBimDrawingSvg(request, &diagnostic).empty());
  EXPECT_NE(diagnostic.find("Model length units"), std::string::npos);
  request.projection->metersPerModelUnit = 1.0;
  request.projection->scaleDenominator = 0.0;
  EXPECT_TRUE(ExportBimDrawingSvg(request, &diagnostic).empty());
  EXPECT_NE(diagnostic.find("scale"), std::string::npos);
  request.projection->scaleDenominator = 50.0;

  request.projection->up = {1.0, 0.0, 0.0};
  EXPECT_TRUE(ExportBimDrawingSvg(request, &diagnostic).empty());
  EXPECT_NE(diagnostic.find("orthonormal"), std::string::npos);
  request.projection->up = {0.0, 0.0, 1.0};

  request.projection->origin = {1000.0, 0.0, 0.0};
  EXPECT_TRUE(ExportBimDrawingSvg(request, &diagnostic).empty());
  EXPECT_NE(diagnostic.find("intersects the sheet"), std::string::npos);
  request.projection->origin = {0.0, 0.0, 0.0};
  EXPECT_FALSE(ExportBimDrawingSvg(request, &diagnostic).empty());
  EXPECT_TRUE(diagnostic.empty());
}
