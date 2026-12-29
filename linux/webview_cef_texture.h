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
// owns a frame, and they trade under the mutex.
struct WebviewCefFrames {
    std::mutex mutex;
    WebviewCefFrame painted;    // written by CEF, guarded by mutex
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
    std::lock_guard<std::mutex> lock(frames->mutex);
    frames->painted.rgba.resize(static_cast<size_t>(width) * height * 4);
    frames->painted.width = width;
    frames->painted.height = height;
    webview_cef::SwapBufferFromBgraToRgba(frames->painted.rgba.data(), bgra, width, height);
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
        // Never wait for CEF to finish a paint: keep showing the last frame, as
        // that paint will request another copy once it is done.
        std::unique_lock<std::mutex> lock(frames->mutex, std::try_to_lock);
        if (lock.owns_lock() && frames->hasUnpresentedPaint) {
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

// Drops our ref to an unregistered texture, on the platform thread.
//
// A paint or an upload that began before the texture was unregistered can still
// be using it, and neither holds a ref nor says when it is done. So wait far
// longer than either takes.
static void webview_cef_texture_release(WebviewCefTexture *texture) {
    g_timeout_add_seconds(1, [](gpointer data) -> gboolean {
        // Flutter deletes its GL texture in whichever context is current. Here
        // that is GTK's, where the same name can belong to a texture of GTK's.
        // Restore it after, as GTK can crash when no context is current.
        GdkGLContext *context = gdk_gl_context_get_current();
        gdk_gl_context_clear_current();
        g_object_unref(data);
        if (context != nullptr) {
            gdk_gl_context_make_current(context);
        }
        return G_SOURCE_REMOVE;
    }, texture);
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
