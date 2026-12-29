// SPDX-License-Identifier: Apache-2.0
#include "icons.hpp"

#include <array>

namespace kagami::widgets::icons {
namespace {

using render_2d::UiIconPart;

constexpr UiIconPart line(float x0, float y0, float x1, float y1) {
    return {.shape = UiIconPart::Shape::Line, .rect = {x0, y0, x1 - x0, y1 - y0}};
}
constexpr UiIconPart frame(float x, float y, float width, float height, float radius) {
    return {.shape = UiIconPart::Shape::Frame, .rect = {x, y, width, height}, .radius = radius};
}

constexpr UiIconPart fill(float x, float y, float width, float height, float radius) {
    return {.shape = UiIconPart::Shape::Fill, .rect = {x, y, width, height}, .radius = radius};
}

constexpr std::array kSearchParts{frame(2, 2, 9.5F, 9.5F, 4.75F), line(10.3F, 10.3F, 13.5F, 13.5F)};
constexpr std::array kOpenParts{line(4.5F, 6.5F, 8, 10), line(8, 10, 11.5F, 6.5F)};
constexpr std::array kUpParts{line(4.5F, 9.5F, 8, 6), line(8, 6, 11.5F, 9.5F)};
constexpr std::array kClosedParts{line(6.5F, 4.5F, 10, 8), line(10, 8, 6.5F, 11.5F)};
constexpr std::array kCheckParts{line(3.5F, 8.5F, 6.5F, 11.5F), line(6.5F, 11.5F, 12.5F, 4.5F)};
constexpr std::array kCloseParts{line(4.5F, 4.5F, 11.5F, 11.5F), line(11.5F, 4.5F, 4.5F, 11.5F)};
constexpr std::array kAddParts{line(8, 3.5F, 8, 12.5F), line(3.5F, 8, 12.5F, 8)};
constexpr std::array kInfoParts{frame(2, 2, 12, 12, 6), line(8, 7.5F, 8, 11), line(8, 5, 8, 5.1F)};
constexpr std::array kWarningParts{line(8, 2.5F, 14, 13), line(14, 13, 2, 13), line(2, 13, 8, 2.5F),
                                   line(8, 6.5F, 8, 9.2F), line(8, 11, 8, 11.1F)};
constexpr std::array kExpandParts{line(10, 2.5F, 13.5F, 2.5F),   line(13.5F, 2.5F, 13.5F, 6),
                                  line(13.5F, 2.5F, 9.5F, 6.5F), line(6, 13.5F, 2.5F, 13.5F),
                                  line(2.5F, 13.5F, 2.5F, 10),   line(2.5F, 13.5F, 6.5F, 9.5F)};
constexpr std::array kRevertParts{line(3, 6, 6, 3),
                                  line(3, 6, 6, 9),
                                  line(3, 6, 10, 6),
                                  line(10, 6, 12.4F, 7),
                                  line(12.4F, 7, 13.4F, 9.4F),
                                  line(13.4F, 9.4F, 12.4F, 11.8F),
                                  line(12.4F, 11.8F, 10, 12.8F),
                                  line(10, 12.8F, 6, 12.8F)};
constexpr std::array kRedoParts{line(13, 6, 10, 3),          line(13, 6, 10, 9),
                                line(13, 6, 6, 6),           line(6, 6, 3.6F, 7),
                                line(3.6F, 7, 2.6F, 9.4F),   line(2.6F, 9.4F, 3.6F, 11.8F),
                                line(3.6F, 11.8F, 6, 12.8F), line(6, 12.8F, 10, 12.8F)};
constexpr std::array kSaveParts{line(2.5F, 2.5F, 10.5F, 2.5F),   line(10.5F, 2.5F, 13.5F, 5.5F),
                                line(13.5F, 5.5F, 13.5F, 13.5F), line(13.5F, 13.5F, 2.5F, 13.5F),
                                line(2.5F, 13.5F, 2.5F, 2.5F),   frame(5, 9, 6, 4.5F, 0),
                                frame(5, 2.5F, 4.5F, 3.5F, 0)};
constexpr std::array kModelParts{
    line(8, 2, 13.2F, 5),  line(13.2F, 5, 13.2F, 11), line(13.2F, 11, 8, 14),
    line(8, 14, 2.8F, 11), line(2.8F, 11, 2.8F, 5),   line(2.8F, 5, 8, 2),
    line(2.8F, 5, 8, 8),   line(8, 8, 13.2F, 5),      line(8, 8, 8, 14)};
constexpr std::array kSunParts{frame(5, 5, 6, 6, 3),
                               line(8, 1.5F, 8, 2.8F),
                               line(8, 13.2F, 8, 14.5F),
                               line(1.5F, 8, 2.8F, 8),
                               line(13.2F, 8, 14.5F, 8),
                               line(3.4F, 3.4F, 4.3F, 4.3F),
                               line(11.7F, 11.7F, 12.6F, 12.6F),
                               line(3.4F, 12.6F, 4.3F, 11.7F),
                               line(11.7F, 4.3F, 12.6F, 3.4F)};
constexpr std::array kSpotParts{line(6, 2.5F, 10, 2.5F),     line(6, 2.5F, 3.5F, 8.5F),
                                line(10, 2.5F, 12.5F, 8.5F), line(3.5F, 8.5F, 12.5F, 8.5F),
                                line(8, 11, 8, 13.5F),       line(4.5F, 11, 3.5F, 13),
                                line(11.5F, 11, 12.5F, 13)};
constexpr std::array kRectParts{frame(2, 3, 12, 6.5F, 1), line(8, 12, 8, 14), line(4.5F, 12, 4, 14),
                                line(11.5F, 12, 12, 14)};
constexpr std::array kEntityParts{frame(3.5F, 3.5F, 9, 9, 4.5F)};
constexpr std::array kCameraParts{frame(1.5F, 4.5F, 9, 7, 1.5F), line(10.5F, 7, 14, 5),
                                  line(14, 5, 14, 11), line(14, 11, 10.5F, 9)};
constexpr std::array kPanelLeftParts{frame(2, 3, 12, 10, 1.5F), line(6, 3.5F, 6, 12.5F)};
constexpr std::array kPanelRightParts{frame(2, 3, 12, 10, 1.5F), line(10, 3.5F, 10, 12.5F)};
constexpr std::array kMoveParts{line(8, 1.5F, 8, 14.5F),     line(1.5F, 8, 14.5F, 8),
                                line(8, 1.5F, 6.2F, 3.3F),   line(8, 1.5F, 9.8F, 3.3F),
                                line(8, 14.5F, 6.2F, 12.7F), line(8, 14.5F, 9.8F, 12.7F),
                                line(1.5F, 8, 3.3F, 6.2F),   line(1.5F, 8, 3.3F, 9.8F),
                                line(14.5F, 8, 12.7F, 6.2F), line(14.5F, 8, 12.7F, 9.8F)};
constexpr std::array kRotateParts{
    line(13, 8, 11.8F, 11.4F), line(11.8F, 11.4F, 8, 13),      line(8, 13, 4.4F, 11.5F),
    line(4.4F, 11.5F, 3, 8),   line(3, 8, 4.4F, 4.5F),         line(4.4F, 4.5F, 8, 3),
    line(8, 3, 11.4F, 4.6F),   line(11.4F, 4.6F, 11.6F, 1.8F), line(11.4F, 4.6F, 8.6F, 5.2F)};
constexpr std::array kScaleParts{frame(2, 8, 6, 6, 1), line(8.5F, 7.5F, 13.5F, 2.5F),
                                 line(13.5F, 2.5F, 10, 2.5F), line(13.5F, 2.5F, 13.5F, 6)};
constexpr std::array kAxesParts{line(5, 11, 5, 2.5F),      line(5, 11, 13.5F, 11),
                                line(5, 11, 2, 14),        line(5, 2.5F, 3.6F, 4),
                                line(5, 2.5F, 6.4F, 4),    line(13.5F, 11, 12, 9.6F),
                                line(13.5F, 11, 12, 12.4F)};
constexpr std::array kMagnetParts{line(3.5F, 2.5F, 3.5F, 8.5F), line(3.5F, 8.5F, 5, 12),
                                  line(5, 12, 8, 13.3F),        line(8, 13.3F, 11, 12),
                                  line(11, 12, 12.5F, 8.5F),    line(12.5F, 8.5F, 12.5F, 2.5F),
                                  line(1.8F, 5, 5.2F, 5),       line(10.8F, 5, 14.2F, 5)};
constexpr std::array kPlayParts{line(5, 3, 13, 8), line(13, 8, 5, 13), line(5, 13, 5, 3)};
constexpr std::array kPauseParts{fill(4, 3, 3, 10, 1), fill(9, 3, 3, 10, 1)};
constexpr std::array kStopParts{fill(4, 4, 8, 8, 1)};
constexpr std::array kStepParts{line(4, 3.5F, 10, 8), line(10, 8, 4, 12.5F),
                                line(4, 12.5F, 4, 3.5F), line(12, 3.5F, 12, 12.5F)};
constexpr std::array kFolderParts{line(2, 4, 6, 4),           line(6, 4, 7.5F, 5.5F),
                                  line(7.5F, 5.5F, 14, 5.5F), line(14, 5.5F, 14, 12.5F),
                                  line(14, 12.5F, 2, 12.5F),  line(2, 12.5F, 2, 4)};
constexpr std::array kPrefabParts{frame(2, 2, 12, 12, 2), frame(5, 5, 6, 6, 1)};
constexpr std::array kMaterialParts{frame(2, 2, 12, 12, 6), line(5, 6.5F, 6.5F, 5)};
constexpr std::array kImageParts{frame(2, 3, 12, 10, 1),    line(3, 12, 6.5F, 8),
                                 line(6.5F, 8, 9, 10.5F),   line(9, 10.5F, 10.5F, 9),
                                 line(10.5F, 9, 13, 11.5F), fill(10, 5, 2, 2, 1)};
constexpr std::array kSoundParts{line(2.5F, 6, 5, 6),     line(5, 6, 8.5F, 3),
                                 line(8.5F, 3, 8.5F, 13), line(8.5F, 13, 5, 10),
                                 line(5, 10, 2.5F, 10),   line(2.5F, 10, 2.5F, 6),
                                 line(11, 6, 11, 10),     line(13.5F, 4.5F, 13.5F, 11.5F)};
constexpr std::array kDocumentParts{frame(3, 2, 10, 12, 1), line(5.5F, 5.5F, 10.5F, 5.5F),
                                    line(5.5F, 8, 10.5F, 8), line(5.5F, 10.5F, 8.5F, 10.5F)};
constexpr std::array kConsoleParts{frame(2, 3, 12, 10, 1.5F), line(4.5F, 6, 6.5F, 8),
                                   line(6.5F, 8, 4.5F, 10), line(8, 10, 11.5F, 10)};
constexpr std::array kChartParts{line(2.5F, 13, 13.5F, 13), line(4.5F, 13, 4.5F, 9),
                                 line(8, 13, 8, 4), line(11.5F, 13, 11.5F, 7)};
constexpr std::array kAgentParts{frame(3, 5, 10, 8, 2), line(8, 5, 8, 2.5F),
                                 fill(5.3F, 8, 1.6F, 1.6F, 0.8F), fill(9.1F, 8, 1.6F, 1.6F, 0.8F)};
} // namespace

const UiIcon kSearch = kSearchParts;
const UiIcon kOpen = kOpenParts;
const UiIcon kUp = kUpParts;
const UiIcon kClosed = kClosedParts;
const UiIcon kCheck = kCheckParts;
const UiIcon kAdd = kAddParts;
const UiIcon kClose = kCloseParts;
const UiIcon kInfo = kInfoParts;
const UiIcon kWarning = kWarningParts;
const UiIcon kExpand = kExpandParts;
const UiIcon kRevert = kRevertParts;
const UiIcon kRedo = kRedoParts;
const UiIcon kSave = kSaveParts;
const UiIcon kModel = kModelParts;
const UiIcon kSun = kSunParts;
const UiIcon kSpot = kSpotParts;
const UiIcon kRect = kRectParts;
const UiIcon kEntity = kEntityParts;
const UiIcon kCamera = kCameraParts;
const UiIcon kPanelLeft = kPanelLeftParts;
const UiIcon kPanelRight = kPanelRightParts;
const UiIcon kMove = kMoveParts;
const UiIcon kRotate = kRotateParts;
const UiIcon kScale = kScaleParts;
const UiIcon kAxes = kAxesParts;
const UiIcon kMagnet = kMagnetParts;
const UiIcon kPlay = kPlayParts;
const UiIcon kPause = kPauseParts;
const UiIcon kStop = kStopParts;
const UiIcon kStep = kStepParts;
const UiIcon kFolder = kFolderParts;
const UiIcon kPrefab = kPrefabParts;
const UiIcon kMaterial = kMaterialParts;
const UiIcon kImage = kImageParts;
const UiIcon kSound = kSoundParts;
const UiIcon kDocument = kDocumentParts;
const UiIcon kConsole = kConsoleParts;
const UiIcon kChart = kChartParts;
const UiIcon kAgent = kAgentParts;

} // namespace kagami::widgets::icons
