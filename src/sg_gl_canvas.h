// sg_gl_canvas.h — performance U9.2, the wxGL rendering backend prototype.
//
// Status: **prototype, not the default path.**  It is compiled only when
// -DSIGFLOW_RTL_VIEWER_WXGL=ON, and nothing selects it unless SGRAPH_PERF_BACKEND=1.
// The shipping canvas (SgCanvas, wxGraphicsContext) remains the verified backend; this
// one exists so the two can be compared on the same scene data and the numbers can decide.
//
// What it borrows from the reference waveform viewer (E:/EDA_Race/TEST1 - 1/TEST1):
//   * a wxGLCanvas + wxGLContext owned by the frame, with the context bound per paint;
//   * geometry batched by primitive type into one buffer instead of one draw call per
//     object (WaveformGLRenderer::Flush does the same for waveforms);
//   * text kept out of the geometry pass, because a glyph atlas is a separate problem.
//
// What it deliberately does *not* borrow: the reference captures the panel by reference in
// a worker thread and holds raw objects across the wx event loop.  This class owns its
// buffers, uploads on the UI thread, and reports a diagnostic instead of drawing a white
// window when the driver cannot do what it needs.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <wx/wx.h>
#include <wx/glcanvas.h>

#include <GL/gl.h>
// GL/gl.h on Windows is OpenGL 1.1; the buffer and shader typedefs live in glext.h.  The
// entry points themselves are resolved at run time (see sg_gl_canvas.cpp), because
// opengl32.dll exports none of them.
#include <GL/glext.h>

#include "graph_edit/u9p_scene.h"

namespace sgviewer::gl {

// What the driver actually supports, and why the backend would refuse to run.  A caller
// that gets `ok == false` keeps the wxGraphicsContext path; nothing here can white-screen
// the canvas.
struct Capability {
    bool ok = false;
    std::string reason;
    int major = 0;
    int minor = 0;
    int max_texture = 0;
    bool vertex_buffer_objects = false;
    std::string renderer;
    std::string vendor;
    std::string version;
};

// Must be called with a current GL context.
Capability ProbeCapability();
// The same probe without a context: reports what is missing before one is created.
std::string DescribeAttributes();

// One packed vertex: position in graph units, RGBA in a byte order the shader can read.
struct Vertex {
    float x = 0.0f;
    float y = 0.0f;
    std::uint8_t r = 0, g = 0, b = 0, a = 255;
};

// Packs a draw list into two vertex arrays: triangles (quads and ellipses become quads,
// which keeps the vertex count predictable) and lines.  Text is not packed.
struct PackedScene {
    std::vector<Vertex> triangles;
    std::vector<Vertex> lines;
    std::size_t quads = 0;
    std::size_t line_segments = 0;
    std::size_t ellipses = 0;
    // Identifies the geometry, so an unchanged scene costs no upload at all.
    std::uint64_t revision = 0;
    std::uint64_t bytes() const {
        return (triangles.size() + lines.size()) * sizeof(Vertex);
    }
};

PackedScene Pack(const sigflow::graph_edit::perf::DrawBatch& batch,
                 std::uint64_t revision);

// A label the canvas wants drawn, in screen pixels.  The GL canvas turns it into an atlas entry
// and a textured quad; the wx path draws the same string with wxGraphicsContext.  The request type
// lives in u9p_scene.h because it is backend-neutral - the same reason DrawBatch is there.
using TextRequest = sigflow::graph_edit::perf::TextRequest;

// One textured quad, resolved against the atlas.
struct TextQuad {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
    std::uint32_t rgba = 0xff000000u;
};

struct GlyphVertex {
    float x = 0.0f, y = 0.0f, u = 0.0f, v = 0.0f;
    std::uint8_t r = 255, g = 255, b = 255, a = 255;
};

}  // namespace sgviewer::gl

// The prototype canvas.  It draws *screen-space* geometry: the caller hands it a batch that
// has already been through the same world-to-screen transform the wx backend uses, so both
// backends receive identical numbers and a pixel comparison is meaningful.
class SgGlCanvas : public wxGLCanvas {
public:
    explicit SgGlCanvas(wxWindow* parent);
    ~SgGlCanvas() override;

    // Replaces the geometry.  Uploading happens on the next paint, on the UI thread.
    void SetScene(sgviewer::gl::PackedScene scene);
    // Replaces the labels.  Strings are rasterised into a texture atlas on first use (a cached
    // string costs no upload), then drawn as textured quads with the colour as a tint: the atlas
    // stores coverage only, so one entry serves every colour.
    void SetTexts(std::vector<sgviewer::gl::TextRequest> texts);
    // Not an override of wxWindow::SetBackgroundColour: the clear colour here feeds the GL
    // clear call, not the wx brush.
    void SetCanvasBackground(const wxColour& colour);

    bool Ready() const { return ready_; }
    const sgviewer::gl::Capability& CapabilityReport() const { return capability_; }
    // What the last frame cost, for the comparison report.
    std::string StatsJson() const;
    // Saves the next painted frame as a PNG by reading the OpenGL framebuffer.  PrintWindow and
    // BitBlt cannot capture a GL surface - they return the window's GDI backing store, which is
    // empty for this window - so this is the only honest way to look at what the backend drew.
    void SaveNextFrame(const std::string& path);

private:
    void OnPaint(wxPaintEvent& event);
    void OnSize(wxSizeEvent& event);
    void EnsureContext();
    bool InitialiseGl();
    void UploadPending();
    void UploadTexts();
    void ReleaseGl();
    // Rasterises one string into the atlas and returns its cell, or false when the atlas is full.
    bool AtlasEntry(const sgviewer::gl::TextRequest& request, sgviewer::gl::TextQuad* quad);
    void ResetAtlas();

    wxGLContext* context_ = nullptr;
    sgviewer::gl::Capability capability_;
    sgviewer::gl::PackedScene scene_;
    bool ready_ = false;
    bool initialised_ = false;
    bool upload_pending_ = false;
    bool viewport_dirty_ = true;

    GLuint program_ = 0;
    GLuint triangle_vbo_ = 0;
    GLuint line_vbo_ = 0;
    GLint position_location_ = -1;
    GLint colour_location_ = -1;
    GLint viewport_location_ = -1;

    std::size_t triangle_vertices_ = 0;
    std::size_t line_vertices_ = 0;
    std::uint64_t uploaded_revision_ = 0;
    std::uint64_t drawn_revision_ = 0;
    std::size_t uploads_ = 0;
    std::size_t uploaded_bytes_ = 0;
    std::size_t frames_ = 0;
    std::size_t draw_calls_ = 0;
    double last_frame_ms_ = 0.0;
    wxColour background_ = wxColour(250, 250, 252);

    // --- text ----------------------------------------------------------------- //
    std::vector<sgviewer::gl::TextRequest> pending_texts_;
    std::vector<sgviewer::gl::GlyphVertex> glyph_vertices_;
    bool text_pending_ = false;
    GLuint text_program_ = 0;
    GLuint glyph_vbo_ = 0;
    GLuint atlas_texture_ = 0;
    GLint text_position_location_ = -1;
    GLint text_uv_location_ = -1;
    GLint text_colour_location_ = -1;
    GLint text_viewport_location_ = -1;
    GLint text_sampler_location_ = -1;
    static constexpr int kAtlasSize = 1024;
    int atlas_x_ = 1;
    int atlas_y_ = 1;
    int atlas_row_height_ = 0;
    // Keyed by text + size + style, so the same label is rasterised once.
    std::map<std::string, sgviewer::gl::TextQuad> atlas_entries_;
    std::size_t atlas_uploads_ = 0;
    std::size_t atlas_hits_ = 0;
    std::size_t atlas_misses_ = 0;
    std::size_t atlas_resets_ = 0;
    std::size_t text_quads_ = 0;
    std::string shot_path_;
};
