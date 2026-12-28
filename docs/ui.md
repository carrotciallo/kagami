# Phase 8 LLD — Text & UI

Status: **final (owner sign-off 2026-12-16)** · 2026-12-16 · Charter §11, §13 (stages 7–8, Invariants 2–4),
§14.3–§14.4, §21.2 · roadmap Phase 8

This document fixes the design, gates and milestones of Phase 8. Thresholds marked *(calibrate)*
are set from the first measurement of the milestone that builds them and then frozen here.

## 1. Scope and Starting Point

**In scope**: everything listed under roadmap Phase 8.

**Out of scope**:
- Pure 2D, HD-2D sprites and Box2D (engine v2). §14.1–§14.2 guardrails still bind: §2.3 keeps
  the pure-2D dead-pass path open.
- Color emoji (COLR/CBDT/SVG glyphs). MSDF is monochrome; emoji render as their outline glyph or
  as tofu.
- Vertical CJK layout, ruby and text along paths.
- Typing through an installed Windows input method. Tests drive the TSF document and the IMM32
  messages themselves (§5.3).
- Settings, save and pause menus, which are content for Phase 10b. Phase 8 builds the widgets
  they use.
- Additional locales' fonts (Japanese, Korean). The fallback chain takes them as assets later.

**Starting point** (main at 80398e3):

| Today | Replaced by |
| :--- | :--- |
| `render_2d` is CPU only: `FontLibrary`, `shapeLine` (SheenBidi + HarfBuzz, per-character fallback), `GlyphAtlas` (msdfgen into shelf-packed RGBA8 pages with dirty regions) | GPU quad batcher, atlas upload, paragraph layout (§3, §4) |
| Bundled Noto Sans, Arabic, Hebrew, SC (GB2312 level 1 subset) | Unchanged; the chain order becomes data (§4.4) |
| `encodeMain` composites nothing: "Mirror-0 has no UI target" (`output.slang`) | Stage 7 `UIColorAndAlpha` composited in linear light before the single encode (§2) |
| `PaperWhiteNits` fixed at 203 (rendering.md §10.3) | A `FrameTarget` field, 203 by default (§2.2) |
| `TextEvent` carries ≤ 4 bytes of committed UTF-8; no preedit | `text-input-v3` / IMM32 preedit and commit events (§5) |
| No retained UI, no debug overlay | Retained UI layer (§6) and a debug panel in dev builds (§7) |
| The RHI draws only mesh tasks (`drawMeshTasks`) | Unchanged: UI geometry is emitted by mesh shaders (§3.2) |

## 2. Frame Integration (Stages 7 and 8)

### 2.1 Ownership across siblings

`renderer` and `render_2d` are L3 siblings and must not include each other (Charter §5). They meet
through `render_graph` (L2), which both already use:

```cpp
// renderer.hpp
struct OverlayRecorder {             // Stage 7, recorded into the renderer's frame graph.
    // Returns `target` after its last write, or `target` unchanged when nothing was drawn.
    Result<rg::TextureId> (*record)(void* context, rg::RenderGraph& graph, rg::TextureId target,
                                    platform::Extent extent);
    void* context = nullptr;
};
struct FrameTarget {
    ...
    std::optional<OverlayRecorder> overlay;   // null: no UI, the composite is skipped
    float paperWhiteNits = 203.0F;
    std::optional<TargetRect> viewport;       // the part that the scene fills; null: all (§2.5)
    SceneMode scene = SceneMode::Render;      // None: menu-only frame (§2.3)
};
```

The renderer creates `UIColorAndAlpha` (RGBA16F, native extent) and calls `record`. `render_2d`
adds its passes to the same graph, so barriers come from the graph and stay correct. The first UI
pass clears the target. `record` returns the target's new version, which `encodeMain` reads,
because the graph rejects reads of stale versions. If the returned id equals the one passed in,
nothing was drawn, and the renderer skips the composite and the target is culled as dead. The application (`apps/` or `runtime`) owns both objects and connects them. A plain
function pointer and context are enough for the single caller, so no interface type is added
(AGENTS.md §4.6).

### 2.2 Linear-light composite (Charter §13 Invariant 4)

UI content is authored in sRGB (Rec.709). Stage 7 writes **premultiplied linear Rec.709, where
1.0 is paper white**. Stage 8 (`encodeMain`):

```text
ui     = UIColorAndAlpha(p)                               // premultiplied, 1.0 = paper white
uiNits = toOutputPrimaries(ui.rgb) * paperWhiteNits       // Rec.709 → Rec.2020 for HDR10/scRGB
out    = uiNits + HUDless(p) * (1 - ui.a)                 // cd/m², linear
encode(out)                                               // sRGB, PQ or scRGB, exactly once
```

For SDR output the renderer ignores `FrameTarget::paperWhiteNits` and uses the encoding's
100 cd/m² white, so UI 1.0 maps to code value 255. The 203 cd/m² default applies to HDR10 and
scRGB only. Blending onto encoded values does not occur anywhere.

**Linear-blend text weight**: blending anti-aliased glyph coverage in linear light makes dark text
on light backgrounds look thin and light text on dark backgrounds look bold. The text shader
remaps coverage continuously by the text color's linear luminance `Y`:

```text
a' = lerp(1 − (1 − a)^g, a^g, Y)        g = 2.2
```

Dark text (`Y = 0`) gets more coverage, light text (`Y = 1`) less, and `a' = a` at the ends `a = 0`
and `a = 1`. With `g = 2.2`, remapped linear blending has the stem weight of sRGB-space blending
within 1.3 % for black and white text (G-text). Only coverage changes; colors still blend linearly.

### 2.3 Menu-only frames

With `SceneMode::None`, the renderer declares no stage 2–6 passes, and `encodeMain` composites the
UI over black. Only the encode pipeline has to be built, so a loading screen can show while the 3D
pipelines still compile. Title and loading screens use this. Pure-2D gameplay (engine v2) follows the
same path, which keeps Invariant 3 open. The renderer treats the first 3D frame after menu-only
frames as if `FrameDesc::resetHistory` were set, the same path a camera cut uses, so no stale
temporal history is reprojected.

### 2.4 Frame generation

UI never enters `HUDless` (Invariant 2). For a swapchain with generated frames, `encodeMain` writes
`HUDless` alone, and `composeMain` puts the UI over the generated and the rendered frame in `present()`
([rendering.md](./rendering.md) §7.10).

### 2.5 Viewport and held image

A tool shows the scene in a part of its window (RFC 0006 §3.4). The scene renders at the size of `FrameTarget::viewport`, with its
aspect ratio, and `encodeMain` puts it there. The overlay covers the whole target, and around the viewport it is on black.
`pickPixel` and all readbacks but `Display` count in the viewport.

`SceneMode::RenderAndHold` writes `HUDless` into a texture that stays, 8 bytes per pixel of the viewport. `SceneMode::ShowHeld`
composites the overlay over that image without any 3D pass, so a panel changes while the scene stands still. This is no reset: the
next 3D frame goes on from the histories, the exposure and the jitter that are there. A frame that reallocates the targets of another
size drops the image. The caller decides when the scene has to be rendered again; the renderer does not look for changes.

Neither works on a swapchain with generated frames, which need the whole image of each frame.

## 3. Quad Batcher (`render_2d`)

### 3.1 Data

One `UiQuad` per primitive (shader_lib, scalar layout, `static_assert` + reflection check):

```text
UiQuad (48 B)
  float2 position; float2 size;        // pixels, top-left origin (Charter §4 screen space)
  float2 uv0; float2 uv1;              // atlas or image rect; rounded: uv0.x = corner radius
  uint   color;                        // sRGB 0xRRGGBBAA, straight alpha; converted in the shader
  uint   texture;                      // bindless index of an image or atlas page
  uint   kindClip;                     // kind | clip index << 8
  float  param;                        // kind-specific, see below
```

| Kind | `param` |
| :--- | :--- |
| `solid` | unused |
| `image` | unused |
| `rounded` | border width inside the edge; 0 fills the shape |
| `msdf` | unused; the shader derives the distance range from the quad's texel density |
| `sdf` | outline or shadow: edge offset in pixels (the A-channel true SDF) |
| `shadow` | unused; `uv0` = corner radius and sigma of a Gaussian blur, the quad reaches three sigma past the shape |
| `line` | width; `uv0` and `uv1` are the ends, which are round |
| `gradient` | corner radius; `color` is the color at the top left, and `uv0` and `uv1.x` hold the other three as numbers `0xRRGGBB` |

One quad has one color, except a `gradient`, which mixes its four as encoded values, as color pickers
expect. A bordered rounded box is two quads (fill, then border), and outlined or
shadowed text is drawn as its `sdf` quads first, then its `msdf` quads, so no quad needs a second
color. `setGroup()` moves and fades the quads added after it,
each on its own, so overlapping quads of a fading group show through each other.

Quads are drawn in submission order (painter's algorithm), so there is no depth. Clip rectangles
live in a per-frame array, and the pixel shader discards outside them with analytic coverage on
fractional edges. Rounded rectangles use an exact SDF.

### 3.2 Pass

`ui_quads` is one mesh-shader draw per frame. Each workgroup takes 32 quads and emits 128
vertices and 64 triangles, so the RHI gains no vertex-input draw. Quads and clip rectangles come from
one upload buffer per frame in flight by buffer device address; it grows to the largest frame. All
textures are bindless, so the whole UI is one draw (up to 2,097,120 quads, the mesh-workgroup limit).

### 3.3 Images

UI images are `render_2d` textures created through `rhi` and registered in the global bindless
set. Color images are sRGB formats, data images UNORM (Charter §11.1). They are loaded through the
existing KTX2 path and kept fully resident; Phase 7b streaming does not apply to them. The
`ImageStore` of a `QuadBatcher` holds them by name; a `ui_image_upload` pass copies new ones before
`ui_quads`.

### 3.4 RHI prerequisites

- `copyBufferToTextureRegion(buffer, offset, texture, mip, x, y, width, height)` for new glyph
  images.

Nothing else: the UI draws with mesh shaders, which the RHI already supports.

## 4. Text

### 4.1 Rendering

- **Atlas**: `GlyphAtlas` pages are 2048² RGBA8 (MSDF in RGB, true SDF in A for outlines and
  shadows), made by `msdfgen::generateMTSDF` at a 48 px em with a 12 px range and drawn at any size.
  Signs come from msdfgen's nonzero-fill scanline pass, because TrueType and CFF contours wind in
  opposite directions. The first lookup of a glyph starts a job; the glyph draws from the UI frame
  after the job is done. Finished images are packed at the start of a UI frame, at most 4 MiB per
  frame, and copied into their page by a `ui_glyph_upload` pass before `ui_quads`. With 8 pages full,
  the least recently used one is emptied, but never one the previous UI frame drew from: its glyphs
  would flicker, so the new ones wait instead. `waitForGlyphs()` completes the text for captures.
- **Coverage**: four field samples per pixel, half a pixel apart. One sample overestimates strokes
  thinner than a pixel; its RMS error on 12–16 px text is 2.4 to 3.4 times as large.
- **Small sizes**: the 12 px CJK case of G-text passes from the same images, so there is no second
  generation for small sizes. Its error comes from dense characters: a 32 px em gives an ink FLIP of
  0.066, 48 px 0.055 and 64 px 0.051.
- **Effects**: outline and drop shadow come from the A-channel SDF, drawn as `sdf` quads under
  the glyph (§3.1). The field limits an outline to about a ninth of the pixel size.

### 4.2 Paragraph layout

`layoutParagraph(fonts, styleRuns, text, maxWidth, align, maxLines) -> TextLayout` follows UAX #9 and
UAX #14 in this order:
1. SheenBidi resolves the paragraph's embedding levels in logical order.
2. Itemize by level, script, font fallback and style run, then shape each item with HarfBuzz. This
   reuses `shapeLine`'s internals, which become a logical-order step.
3. Break at UAX #14 opportunities (§4.3) so that each line fits `maxWidth`. A word longer than the
   line breaks at grapheme boundaries (UAX #29, also from libunibreak). Where a break falls at a
   glyph HarfBuzz flags `HB_GLYPH_FLAG_UNSAFE_TO_BREAK`, the text on both sides of the break is
   shaped again as separate runs, so Arabic joining and ligatures are correct at line ends.
4. Reorder each line visually (UAX #9 rules L1–L2) and position it with start, end or center
   alignment. Start and end follow the paragraph direction.
5. With more lines than `maxLines`, cut the last one at the longest grapheme boundary that leaves
   room for an ellipsis, without spaces before it. The cut text is shaped again in the direction of
   its paragraph, so the ellipsis lands at its logical end. It is `…` in the font before the cut, or
   `...` when that font has none.

`TextLayout` keeps, per glyph, the source byte cluster and the caret positions. Hit testing,
selection and the IME cursor rectangle (§5) read them. The style runs are color, font chain, size
and underline; a markup language is not part of Phase 8.

### 4.3 Line breaking

UAX #14 line breaking uses **libunibreak** (zlib license, in the AGENTS.md §3.4 allow-list;
approved by the owner 2026-12-16). It is small, has no dependencies, and ships `LineBreakTest.txt`
conformance tests. U1 pins a release at least two weeks old with SHA-256 in
`cmake/KagamiDependencies.cmake` and records the license check. Thai, Lao and Khmer need dictionary
breaking, which libunibreak does not provide, so those scripts stay out of scope.

### 4.4 Fonts and fallback

A fallback chain is an ordered list of `FontId`s that the caller passes to layout and to `UiTree`; no
system font lookup happens (no `fontconfig`). `UiRuntime` takes the chains from a font set, a cooked
asset that names the fonts and has a chain per locale ([gameplay.md §9](./gameplay.md#9-application-ui-and-navigation-g5-g6)).
Adding a locale means adding a font file (OFL-1.1, recorded in `assets/licenses.json`) and one chain. The
tests use the fonts of `assets/fonts` in the order Noto Sans → Arabic → Hebrew → SC.

## 5. IME (`platform`)

### 5.1 Events and state

`WindowEventPayload` gains a `TextInputEvent` variant. Commit text has no 4-byte limit, so the
event holds a short string. Text input is rare, so the allocation is acceptable.

```cpp
struct TextInputEvent {
    std::variant<Preedit, Commit, DeleteSurrounding> change;
};
struct Preedit { std::string utf8; std::int32_t cursorBegin, cursorEnd; };  // -1: hide cursor
struct Commit { std::string utf8; };
struct DeleteSurrounding { std::uint32_t beforeBytes, afterBytes; };
```

`Window::setTextInput(const TextInputState&)` enables or disables input and sends the cursor
rectangle, the content purpose (normal, password, number) and the surrounding text. The cursor
rectangle is in framebuffer pixels, like `MouseMoveEvent`; each backend converts it (Wayland
divides by the content scale to surface-local logical pixels, Win32 uses client pixels as is).
Preedit cursor offsets and `DeleteSurrounding` counts are UTF-8 bytes on every platform. The
focused text field (§6) calls `setTextInput` whenever focus, the caret or the contents change. The
Wayland window commits only a changed state and reports an empty preedit only to end a composition,
so an input method that answers every commit cannot start a loop. On Win32 a password field has no
input method; its characters arrive as `TextEvent`.
`TextEvent` stays for plain key text while no IME is active.
A held key sends `KeyRepeatEvent`, and its `TextEvent` again, at the rate the user set up: on Wayland
the window makes them from `wl_keyboard.repeat_info`, on Win32 they are the repeated `WM_KEYDOWN` and
`WM_CHAR`. Text fields and sliders act on it; the action map ignores it. On Wayland the text
of a key goes through the compose table of the locale, for dead keys without an input method.

A `KeyEvent` names the key by its place (`key`), which is what games bind, and by its label in the
user's layout (`label`), which is what shortcuts mean: Ctrl+Z is the key labelled Z on a German keyboard too.
Keys of a layout without Latin letters keep the label of their place. A press in `MouseButtonEvent` counts
its clicks: within the time and distance set in Windows, or 400 ms and 4 logical pixels on Wayland,
which has no such setting.

### 5.2 Wayland (`text-input-unstable-v3`)

`text-input-unstable-v3.xml` ships in every wayland-protocols release the build accepts (≥ 1.32);
`cmake/KagamiLinuxPlatform.cmake` adds it to the generated client headers, and the server header
for the mock compositor. Then
- get one `zwp_text_input_v3` per `wl_seat`;
- send `enable` only between the text input's `enter` and `leave` for our surface, and only while
  a text field has focus; send `disable` on `leave` or focus loss;
- send `set_surrounding_text` (clamped to 4,000 bytes around the caret, on UTF-8 boundaries),
  `set_content_type` and `set_cursor_rectangle`, then `commit`, counting commits;
- buffer `preedit_string`, `commit_string` and `delete_surrounding_text` until `done(serial)`, then
  apply them in the protocol's order: delete, commit, preedit. A `done` without a
  `preedit_string` clears the preedit. The protocol says a `done` whose serial differs from the
  commit count is still applied as normal. What the mismatch changes is the outgoing side: state
  changes made meanwhile (surrounding text, content type, cursor rectangle) are held and sent in
  one `commit` after the next `done` with a matching serial. `DeleteSurrounding` offsets are
  clamped to the field's current contents.

### 5.3 Win32 (TSF and IMM32)

**TSF** (`win32_tsf.cpp`): when text input first turns on, the window gets a document in the Text
Services Framework. Input methods, the emoji panel and dictation edit it directly.

- The document is transitory. It holds the composition, or text inserted without one, and is emptied
  once the text is final. It does not contain the surrounding text, so text services cannot reconvert
  or correct what is already committed.
- Nothing is reported while a text service holds a lock. When the last lock ends, text before the
  composition → Commit, and the composition → Preedit with the selection as its cursor. An input method
  that makes the first part of a composition final therefore gives a Commit and a shorter Preedit.
- The document belongs to the window only while a field is active that is no password. Turning text
  input off drops an unfinished composition and reports an empty Preedit. The window then has an
  empty document, which text services ignore: without any, the framework of a busy machine keeps
  the old one focused (#459). For the same reason the window moves the focus of the framework itself
  when it gets the keyboard focus.
- Candidate windows go to the cursor rectangle, and follow it and the window. The application does
  its own layout, so every range of the text has that rectangle.
- A key that an input method takes arrives as `VK_PROCESSKEY` and is no key press: the Enter that ends
  a composition must not submit the field. Its release still arrives.
- `TextInputPurpose::Number` has no effect: no input scope is reported.

**IMM32** stays connected for input methods without TSF. It also does all the work where TSF is not
available, for example when the application made the thread a multithreaded apartment. An input method
uses one of the two, so nothing arrives twice. Wine's own input methods use IMM32.

- `WM_IME_STARTCOMPOSITION`: start; returns 0 so no system composition window opens.
- `WM_IME_COMPOSITION`: `GCS_RESULTSTR` → Commit, then `GCS_COMPSTR` → Preedit, with
  `GCS_CURSORPOS` converted from UTF-16 code units to UTF-8 bytes. The handler returns 0 without
  calling `DefWindowProcW`. Otherwise the result string also arrives as `WM_CHAR`, and every
  committed character would be inserted twice.
- `WM_IME_ENDCOMPOSITION`: an empty Preedit.
- `ImmSetCompositionWindow` and `ImmSetCandidateWindow` place the candidate window from the
  cursor rectangle.

The message handler reads composition strings through one function pointer that defaults to
`ImmGetCompositionStringW`. Tests under Wine, which has no active IME, replace it and send the
`WM_IME_*` messages directly.

The TSF tests act as a text service on the window's thread. On Windows they cover inserted text,
positions and compositions; Wine's framework has neither views nor compositions, so there they cover
inserted text and focus. No test types through an installed input method.

### 5.4 Clipboard, dropped files and pointer shapes

`Window::setClipboard()` puts UTF-8 text on the clipboard. `Window::requestPaste()` asks for its text, and a
`PasteEvent` brings it with LF line ends; nothing comes if the clipboard holds no text. The answer is an event because
on Wayland another program has to send it.
- **Wayland**: `wl_data_device` from the core protocol. Copies and pastes go through pipes, which `pollEvents()`
  serves without waiting: a transfer without a byte for 2 s ends, a paste over 16 MiB or not in UTF-8 is dropped.
  The window answers its own paste itself. The text leaves the clipboard when the program ends, unless the desktop
  keeps it.
- **Win32**: `CF_UNICODETEXT`; the event is there at the next `pollEvents()`.

Files dropped on the window come as one `FileDropEvent` with their absolute paths and the point of the drop. Nothing comes for
other things. Wayland takes `text/uri-list` through the same pipes as a paste, and Win32 takes `WM_DROPFILES`.

`Window::setCursor()` picks a shape of the system's theme, on Wayland through `wp_cursor_shape_v1`. Without that protocol the
shape stays that of the compositor.

## 6. Retained UI

### 6.1 Split across layers

| Layer | Content |
| :--- | :--- |
| `render_2d` (L3) | node tree, styles, layout, hit testing, focus and navigation, drawing into the batcher; emits a UI event queue. Gains `platform` (L0) in its `DEPS` for window events and `setTextInput` |
| `runtime` (L4) | loads UI documents (JSON, schema-validated like scenes), binds node properties to ECS and script values, turns UI events into actions or script calls, locale string tables |
| `agent_mcp` (L5) | `ui_describe` (node ids, roles, text, rects, focus) and `ui_activate` (activate a node by id) for agent-driven tests, in the spirit of Charter §21.2 |

### 6.2 Nodes and layout

Node kinds: `box`, `text`, `image`, `button`, `toggle`, `slider`, `text_field`, `list` (virtualized
rows) and `scroll`. Layout is an in-house flexbox subset: row or column, padding, gap,
main/cross alignment, `grow`, min/max size and absolute overlay. It runs once per dirty subtree. A node
without a width or height takes that of its text or of its children in flow; `list` and `scroll` nodes
need a size, `grow` or stretching. Children do not shrink below their size, so a long text in a row
pushes its siblings out. Right-to-left locales align their text to the right, but rows are not
mirrored.
A `UiTree` can have a second font for numbers (`numberFont()`), which a node names as its `font`; the tools use a monospaced one,
so that digits stay in their columns.
Units are logical pixels times the window's content scale (`ResizeEvent::scale`). Snapping to
whole pixels happens after scaling, so 1 px borders stay sharp.

A node that is not `shown` takes no space and no input and draws nothing. The root is always shown. A node that
is not `enabled` keeps its place, but it and everything in it are dim and take neither focus nor input.

**Long lists**: a `list` lays out the rows in view only. With `setRowCount()` it needs nodes for no others
either: `rowsInView()` tells which rows to have, `setRows()` says which child stands in which row, and
`revealRow()` scrolls to one. `setOrder()` puts the children of any node into another order without new nodes.

**Bindings** refresh every frame: `text` of a string or a number, `value` of a toggle or
slider, and `shown`, which hides the node while the value is 0. Their `source` is a component field
(`ecs`), a slot of a `ScriptState` (`luau`) or the application itself (`app`), which is for what is no part of
the world, such as settings.

### 6.3 Input

- **Pointer**: hit test in reverse paint order; hover, press and release with capture. A button with a `drag`
  (to the side, up and down, or both ways) reports its drags once the pointer has moved 3 logical pixels, and then no click.
  An `area` button reports the point of the pointer in it from the press on, for example for a color.
  Buttons report double clicks after both clicks. A right click goes to the nearest node with
  `contextMenu`.
- **Drag and drop**: a button `carries` a kind of thing, and a node `accepts` one. The button reports
  `CarryStart` and `DragEnd`, and between them the node under the pointer reports `Drop` with the id of the button.
  The target has a ring; without one the pointer says that a drop does nothing. Escape gives up.
- **Popups**: `openPopup()` shows a hidden child of the root above the rest. It stands below or beside an
  anchor, at the pointer, or fills the window; it changes sides where it has no room, and closes with its anchor.
  A `scroll` node takes the size of its content, up to the window.
  - *Menu*: a press beside it, Escape, the East button of a gamepad or a change of the window closes it.
    The press does nothing more, unless it is on another button. Menus open above each other;
    a press on the item that one stands beside keeps it open.
  - *Dialog*: keeps the pointer and the keys from everything below it until it closes.
  - *Hint*: takes no input.

  Menus and dialogs hold the focus and give it back.
- **Scroll bar**: a `list` or `scroll` node with a `thumb` color shows one while its content is longer. Its thumb
  can be dragged, and a press beside it moves it there.
- **Keyboard**: one focused node. Tab and Shift+Tab move in document order, and the arrow keys as the
  buttons of a gamepad do, once a node has the focus. Text fields consume
  text and IME events (§5) and, while focused, every key except Escape and F1–F12. Shift with a caret key or a
  drag of the pointer selects, Ctrl+A selects all, and what is typed replaces the selection. Ctrl+C, X and V copy,
  cut and paste; a password is never copied, and line ends become spaces. Ctrl+Z undoes, Ctrl+Y or
  Ctrl+Shift+Z redoes, up to 100 steps; typing without a move of the caret is one step. A double click selects
  a word, a third click all.
- **Lists with `keys`**: a `list` or `scroll` node can hold the focus for the buttons and toggles in it. It reports the arrow
  keys, Page Up and Down, Home and End as `Key`, and Enter or Space as `Activate`; Tab passes its rows.
- **Shortcuts**: `addShortcut()` names a key by its label, with exactly its modifiers; AltGr is none, since it types.
  A focused text field edits and types first, and open menus and dialogs hold shortcuts back.
- **Text fields with `keys`** report Up, Down, Page Up and Page Down as `Key`, for a list below them that the text filters.
- **Window**: once a frame `UiTree::sync()` hands the window the text input state (§5.1), copied text, the wish to paste
  and the shape of the pointer: a text cursor over text fields, an arrow over buttons that drag, in the direction in which they do. A paste
  whose field has lost the focus meanwhile is dropped.
- **Gamepad**: spatial navigation picks the nearest focusable node in the pressed direction,
  weighted by alignment. A node may name explicit neighbors. Left and right move a focused slider.
- UI input is routed before gameplay actions. A consumed event does not reach the `ActionMapper`.
  A release follows its press: it is consumed only if the press was, so a key held before a field took
  the focus still releases in gameplay.

### 6.4 Determinism and replay

The UI is not part of simulation state. A UI interaction enters the journal as the action or
command it produces at the tick boundary, never as pointer coordinates. Replay therefore does not
depend on layout, resolution or fonts. The existing input-replay tests gain a UI-driven case.

What concerns only the application is no command: `UiRuntime::setApp()` takes functions that read and
write the `app` values and that receive the events a document dispatches to `"app"`. The UI calls them as
soon as the event comes, so menus work over a paused world, and a journal has none of it.

### 6.5 Drawing

`UiTree::draw(batcher, images)` walks the laid-out tree in the reverse of the hit-test order and uses
the same clip rectangles, so what a pointer hits is what shows there. Nodes outside their clip
rectangle draw nothing; lists only visit visible rows.

- **Look**: each kind has a built-in dark look. `UiPaint` (`paint` in a document: `fill`, `border`,
  `accent` as `#RRGGBB[AA]`, `radius`, `borderWidth`) overrides parts of it, and `textColor` and
  `textSize` set the text. Hover lightens the fill, press darkens it, and the focused node gets a ring
  in its accent color, with a gap that keeps it apart from a fill of the same color. There is no theme
  object until a second theme needs one. A tool can keep that ring for the keyboard
  (`setPointerFocusRing(false)`); a text field then shows its focus by its border.
- **Shadows and icons**: a node may cast a blurred shadow. Icons are lines, frames and boxes on a 16-unit grid in
  the text color of their node (`UiIcon`), so they need no asset and are sharp at any scale.
- **Gradients and plots**: `UiPaint::gradient` gives a node four corner colors in place of its fill. `setPlots()` draws
  lines through a row of values over the fill, with gaps where a value is NaN.
- **Transitions**: with a `transition`, hover, press, a toggle and the appearance of a node take that many seconds.
  The owner calls `advance()` before it draws; false means that the last quads are still right, so an idle
  UI records none. Without that call nothing fades.
- **Images**: a node names an image of the batcher's `ImageStore` (§3.3); an unknown name shows as
  magenta. With a `slice`, the borders keep their size, as many logical pixels wide as they have
  pixels, and the rest stretches between them. The nine quads meet at whole pixels, and the stretched
  ones sample from texel center to texel center, so that filtering does not smear the border.
- **Text fields** lay out the committed text with the preedit at the caret, underlined. The caret and
  the IME rectangle follow the preedit's cursor. A text taller than the field scrolls to its caret.
  Passwords show one U+2022 per character; the text itself is never shaped or drawn.
- **Buttons** center their own `text`. Text sizes to whole pixels plus one, so that snapping a node's
  edges never wraps it.

### 6.6 MCP tools

A host that shows a UI passes its `UiRuntime` and `ActionMapper` to `agent_mcp::Session`. No
application does so yet; the tests do.

- **`ui_describe`** (Perception) returns every node in document order: `id`, `parent`, `kind`, `text`,
  `value`, `visible` and `rect`, plus the `focused` node. Rectangles are framebuffer pixels of the
  last layout, and a node that was not laid out (a list row scrolled away) has none. A disabled node
  reports `"disabled": true`. A password field reports `"password": true` and never its text or length.
- **`ui_activate`** (SceneEdit) focuses a node and presses it, as gamepad South would: it clicks a
  button, flips a toggle or submits a text field. It refuses any other kind, and any node outside its
  clip rectangles. It does not test whether another node covers it. Sliders, typing and scrolling
  have no tool. It fails inside an open transaction, whose rollback could not undo the input.
- **Timing**: the events join the queue of player input, behind what is already pending, and apply in
  `UiRuntime::applyInput()` at the next tick boundary. The journal holds the resulting action or
  command (§6.4), so a session driven by `ui_activate` replays without the UI.
- **`sim_step`** applies pending UI input before each tick and refreshes the bindings afterwards, since
  its host runs no input clock. The first failure of a UI script or binding comes back as `ui_error`.

### 6.7 Editor (Phase 12, ED0c)

Run `kagami_editor [--assets DIR] [--scene NAME]`; without arguments it opens the `garden` scene of
the diorama, which the target `kagami_diorama_assets` cooks. The program lives in `apps/editor/` and
is not built for shipping. Its world is paused and never ticks, and a new cook changes the models in the open scene.
The interface is Chinese when the locale is. Its components come from `apps/common/widgets/` (RFC 0006 §5.1), and
*View > Component gallery*, *View > Data components* and *View > Docking* show them all.

- **Work view and full view**: F4 changes between docked panels and floating ones over the whole scene.
- **Docking**: in the work view a panel moves by its tab: into another group, beside a group or the scene, to an edge of the
  window, or over the scene, where it floats. A colored area shows the place first, and Escape gives up. The gaps between
  panels resize them. *View > Reset the panels* brings the first layout back. The layout is
  kept over a restart in `panels.txt`, in the configuration directory of `dev.kagami.editor` or below `--user-dir`.
- **Commands**: one table (`apps/editor/shell_commands.cpp`) names every command with its icon and shortcut. The menus, the tool bar
  and the command palette show it, so a command looks and acts the same everywhere. Ctrl+Shift+P opens the palette: type
  to filter, choose with the arrow keys, and run with Enter. Ctrl+1 and Ctrl+2 show and hide the outliner and the inspector,
  and Ctrl+F goes to the filter of the outliner.
- **Dropped files** get an answer that they cannot be imported yet; ED2 brings the import.
- **Outliner**: rows by kind, a filter by name. Control and Shift select several rows. A right click opens the menu of the
  selection. The first row, *Scene*, stands for the settings of the scene: camera, sky, fog, sound and the like.
- **Entities**: *Create* puts an empty entity or a light 5 m in front of the view. Ctrl+D duplicates the selection, Ctrl+X, Ctrl+C and
  Ctrl+V take it over the clipboard, also into another scene, and Delete removes it. The clipboard holds the text of a scene
  file. Copies get names and `Persistent` keys of their own, and what refers to an entity that was copied too refers to
  its copy. What names a removed entity names none afterwards.
- **Inspector**: every component of the selection with all of its fields, made from the schema
  ([data model §1](data_model.md#1-schema-and-generator)), with an arrow at what differs from its default. *+* adds a component, and the
  cross in its header removes it. F2 renames. A field that names an asset or an entity opens a list to choose from. Drag a number to the side, with Shift for a tenth and Ctrl for ten
  times the speed, or click it to type; Enter takes the number, Escape does not. With several
  entities it shows what all of them have, and "—" where they differ: a typed value goes to all, and a drag moves each by
  the same amount. Where fields bind each other, such as the two cones of a spot light, the others follow the one that
  changes (`apps/editor/core/component_rules.cpp`); the rest the world refuses, and says why. `FrameBuilder::keepHistory()` marks edits as
  motion, so the image stays clean during a drag.
- **Undo and save** (`apps/editor/core/`, [RFC 0006 §3.3](rfc/0006-editor.md#33-documents-and-history)): the editor opens the
  source file that the scene was cooked from. Ctrl+Z undoes, Ctrl+Shift+Z or Ctrl+Y makes the edit again, and a drag counts as
  one. Ctrl+S writes the file, in which only the edited fields differ; a dot beside the name says that there is something to
  save. The editor asks before it closes without a save, and before it writes over what another program changed. Games see a saved
  scene after the next cook.
- **Scene**: it fills the center of the dock ([§2.5](#25-viewport-and-held-image)). Hold the right mouse button over it to look around, with
  W/A/S/D/Q/E to move and Shift to move faster; R returns to the scene camera.
- **Exposure**, by its slider or the wheel over the scene, belongs to the view and does not change the scene.
- **Drawing on demand** (`apps/editor/redraw.hpp`, RFC 0006 §3.8): after a change the scene renders 128 more frames and its
  image is held. While it is held, a change of the panels draws only them, and without a change no frame is submitted. The panels show
  while the pipelines of the scene build. The scene is coarse while its size changes. Without the focus the window draws at most 15
  frames a second.

To check IME, compose Chinese in the filter, check the preedit and candidate position, then commit and clear it. For
the HDR check, add `--hdr`, confirm HDR10 output and compare UI white with paper white. See
[RFC 0006 §5.2](rfc/0006-editor.md#52-trial-first-ed0a) for the acceptance criteria.

## 7. Debug Panel

In a window of Mirror-0, F3 shows frame times, GPU passes, memory and the residency of streamed resources
(`apps/mirror0/debug_panel.*`). It replaced a Dear ImGui overlay in Phase 12 ([RFC 0006 §5.3](./rfc/0006-editor.md#53-dear-imgui-leaves)).

- It is a panel of the components in `apps/common/widgets/` (RFC 0006 §5.1): it floats, moves by its header, resizes, and
  docks at the sides of the window. Its graph follows every frame. The table below it changes four times a second, so that one
  can read it, folds its sections and filters them by name.
- **Input**: presses, the wheel and typed text over the panel do not reach the viewer; releases always do, so nothing stays held.
- The CMake option `KAGAMI_DEBUG_OVERLAY` defaults to ON unless `CMAKE_BUILD_TYPE` is `Release`. With it OFF, the panel is not
  compiled.
- `app::UiOverlay` (`apps/common/`) draws the panel, and the panels of the editor, over the frame.

## 8. Gates

All GPU gates run under Sync and GPU-AV validation with zero messages. Window and IME tests run on
a private headless compositor, never the live desktop.

| Gate | Test | Pass |
| :--- | :--- | :--- |
| G-compose | UI test card (solid colors, a gray ramp image, 25/50/75% alpha, white at alpha 1) over a 3D frame, SDR, HDR10 and scRGB readbacks | matches a CPU linear-light composite within 1 code value (8-bit SDR, 10-bit PQ) or 1e-3 of one plus the brightest input (scRGB; 3e-3 for sRGB image pixels, the sampler's decode precision); white at alpha 1 decodes to `paperWhiteNits` ± 1 %; blending encoded values fails the test by construction |
| G-text | Latin 12/16/32 px, CJK 12/14/24 px (dense characters included), Arabic, Hebrew, mixed-direction paragraphs, white on black and black on white | against a CPU 16×16-supersampled rasterization of the `hb-draw` outlines: geometry, with the coverage remap inverted and blended linearly: mean FLIP over the inked pixels ≤ 0.06 (measured 0.015–0.055); weight, with the remap: mean stem coverage within 5 % of the reference blended in sRGB space (measured within 1.3 %) |
| G-layout | paragraph layout and UAX #14 | `LineBreakTest.txt` passes; bidi line reorder cases; caret and hit-test round trips |
| G-ime | mock compositor with `zwp_text_input_manager_v3` sending preedit, commit and delete sequences to a window whose frame loop feeds a `text_field`; IMM32 under Wine with injected `WM_IME_*` messages (§5.3) | field contents and caret match the expected sequence; cursor rectangle and surrounding text are sent; commits stop once the text settles. The live Hyprland check is opt-in and was not run |
| G-clip | mock compositor with `wl_data_device_manager` and `wp_cursor_shape_manager_v1`; the real clipboard and cursor under Wine | a copy larger than a pipe arrives whole; a reader that leaves does not end the process; broken text and an owner that never answers are dropped |
| G-ui | layout, hit testing, focus, popups, drag and drop, shortcuts, gamepad navigation, MCP `ui_describe`/`ui_activate`, replay | unit tests pass; a UI-driven replay matches its recorded hashes |
| G-widgets | `apps.widgets`: the component gallery driven by pointer and keys. `widgets_gpu_test.cpp`: its pictures at rest and with open menus, a hint, messages, a dialog and a focused field, at content scale 1, the first two also at 2; docked panels, at rest and while one is carried. `apps.debug_panel` and `debug_panel_gpu_test.cpp` do the same for the debug panel | the values and nodes expected; at most 0.02 % of the pixels have an LDR-FLIP error over 0.1 against `tests/data/goldens/widgets_*.png` (`KAGAMI_UPDATE_GOLDENS=1` rewrites them) |
| G-strip | release build | a CTest in release builds scans every built executable and library with a CMake script (`file(STRINGS)`), so it runs on Linux and MSVC alike: none has the text that the debug panel logs as it starts. Other builds run it on the viewer, where it must find that text and the one of the editor. Packages of games must have neither ([shipping.md §8](./shipping.md)) |
| G-budget | `renderer.gpu.perf`: 5,000 rounded quads that cover the frame once and 2,000 glyphs at 24 px, over a lit frame at 1440p, without validation | median GPU time of stages 7+8 ≤ 0.15 ms on RX 7900 XT (measured 0.099: 0.065 for stage 7, 0.034 for stage 8, which takes 0.021 without UI), inside rendering.md §12's 1.3 ms post line plus RFC 0001's 1.5 ms ceiling. Other GPUs report their time until they have a limit |
| VLM | `ui_gallery_gpu_test.cpp` (opt-in): a settings screen and text specimens over the Mirror-0 room in English, Chinese, Arabic and Hebrew at content scale 1.5, in SDR and as false color of the HDR10 output | no visible artifacts. Passed 2026-12-22, after the first captures showed that boxes ignored the size of their content (§6.2) |

## 9. Milestones

| Milestone | Content | Gates |
| :--- | :--- | :--- |
| U0 | `OverlayRecorder`, `UIColorAndAlpha`, linear composite, `paperWhiteNits`, menu-only frames; quad batcher with solid, image and rounded kinds | G-compose |
| U1 | Atlas upload, MSDF quads, coverage remap, paragraph layout, libunibreak line breaking | G-text, G-layout |
| U2 | `TextInputEvent`, Wayland `text-input-v3`, Win32 IMM32, mock compositor support; `text_field` | G-ime |
| U3 | Retained UI tree, layout, input routing, gamepad navigation; runtime documents, bindings, string tables; MCP `ui_describe`/`ui_activate` | G-ui |
| U4 | Dear ImGui overlay (replaced in Phase 12, §7) and the release strip check | G-strip |
| U5 | Budget, VLM gate, external audit, docs, README | G-budget, VLM |

U0 touches only `encodeMain` and `FrameTarget` in the renderer, so it can land while Phase 7b
works on Stage 3. U2 (platform) can run in parallel with U1.

## 10. Decisions

Signed off by the owner on 2026-12-16. Each can still be reversed before its milestone starts.
1. `renderer` and `render_2d` meet through a `render_graph` recorder callback in one frame graph
   (§2.1).
2. UI is authored in sRGB and composited in linear light with a luminance-based coverage remap
   for text weight (§2.2).
3. Mesh shaders draw UI geometry. The RHI gains no vertex-input draw (§3.2).
4. Layout is an in-house flexbox subset, with no Yoga dependency (§6.2).
5. UI interactions enter replay as the actions they produce (§6.4).
6. IMM32 on Windows in Phase 8, TSF next to it in Phase 10a (§5.3).

**Dependency**: libunibreak (zlib) for UAX #14 line breaking, approved by the owner 2026-12-16 (§4.3).
