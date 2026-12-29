#ifndef WEBVIEW_CEF_TEXTURE_H_
#define WEBVIEW_CEF_TEXTURE_H_

#include <flutter_linux/flutter_linux.h>
#include <gtk/gtk.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>
#include <webview_plugin.h>

struct WebviewCefFrame {
    std::vector<uint8_t> rgba;
    uint32_t width = 0;
    uint32_t height = 0;
};

// CEF paints on its own thread while Flutter's raster thread uploads, and
// Flutter keeps reading the pixels after copy_pixels returns. So each thread
// owns a frame, and they trade through a third one. The mutex is only held to
// swap frames, never to convert one, so neither thread waits for the other.
struct WebviewCefFrames {
    WebviewCefFrame painting;   // CEF's paint thread only
    std::mutex mutex;
    WebviewCefFrame painted;    // latest complete frame, guarded by mutex
    bool hasUnpresentedPaint = false;  // guarded by mutex
    WebviewCefFrame presented;  // raster thread only, stable between copy_pixels calls
};

struct WebviewCefTexture{
    FlPixelBufferTexture parent_instance;
    WebviewCefFrames *frames;
};

struct WebviewCefTextureClass{
    FlPixelBufferTextureClass parent_class;
};

G_DEFINE_TYPE(WebviewCefTexture,
              webview_cef_texture,
              fl_pixel_buffer_texture_get_type())

#define WEBVIEW_CEF_TEXTURE(obj) \
    (G_TYPE_CHECK_INSTANCE_CAST((obj), webview_cef_texture_get_type(), WebviewCefTexture))

// Stores a BGRA frame from CEF. Called on CEF's paint thread.
static void webview_cef_texture_paint(WebviewCefTexture *texture,
                                      const void *bgra,
                                      uint32_t width,
                                      uint32_t height) {
    WebviewCefFrames *frames = texture->frames;
    WebviewCefFrame &frame = frames->painting;
    frame.rgba.resize(static_cast<size_t>(width) * height * 4);
    frame.width = width;
    frame.height = height;
    webview_cef::SwapBufferFromBgraToRgba(frame.rgba.data(), bgra, width, height);

    std::lock_guard<std::mutex> lock(frames->mutex);
    std::swap(frame, frames->painted);
    frames->hasUnpresentedPaint = true;
}

// Drops the painted frame and makes the next copy_pixels present an empty one,
// so a reused texture never shows the page it showed before. Must not run
// during a paint.
static void webview_cef_texture_clear(WebviewCefTexture *texture) {
    WebviewCefFrames *frames = texture->frames;
    frames->painting = WebviewCefFrame();
    std::lock_guard<std::mutex> lock(frames->mutex);
    frames->painted = WebviewCefFrame();
    frames->hasUnpresentedPaint = true;
}

// Called on Flutter's raster thread, which reads @out_buffer until its next
// call here.
static gboolean webview_cef_texture_copy_pixels(FlPixelBufferTexture *texture,
                                                const uint8_t **out_buffer,
                                                uint32_t *width,
                                                uint32_t *height,
                                                GError **error) {
    WebviewCefFrames *frames = WEBVIEW_CEF_TEXTURE(texture)->frames;
    {
        std::lock_guard<std::mutex> lock(frames->mutex);
        if (frames->hasUnpresentedPaint) {
            std::swap(frames->painted, frames->presented);
            frames->hasUnpresentedPaint = false;
        }
    }
    *out_buffer = frames->presented.rgba.data();
    *width = frames->presented.width;
    *height = frames->presented.height;
    return TRUE;
}
static WebviewCefTexture* webview_cef_texture_new(){
    return WEBVIEW_CEF_TEXTURE(g_object_new(webview_cef_texture_get_type(), nullptr));
}

static void webview_cef_texture_finalize(GObject *object) {
    delete WEBVIEW_CEF_TEXTURE(object)->frames;
    G_OBJECT_CLASS(webview_cef_texture_parent_class)->finalize(object);
}

static void webview_cef_texture_class_init(WebviewCefTextureClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = webview_cef_texture_finalize;
    FL_PIXEL_BUFFER_TEXTURE_CLASS(klass)->copy_pixels = webview_cef_texture_copy_pixels;
}
static void webview_cef_texture_init(WebviewCefTexture *self) {
    self->frames = new WebviewCefFrames();
}


#endif // WEBVIEW_CEF_TEXTURE_H_
