#include "include/webview_cef/webview_cef_plugin.h"

#include <flutter_linux/flutter_linux.h>
#include <gtk/gtk.h>
#include <sys/utsname.h>

#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <webview_plugin.h>
#include "webview_cef_keyevent.h"
#include "webview_cef_texture.h"

#define WEBVIEW_CEF_PLUGIN(obj)                                     \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), webview_cef_plugin_get_type(), \
                              WebviewCefPlugin))

struct _WebviewCefPlugin
{
  GObject parent_instance;
  std::shared_ptr<webview_cef::WebviewPlugin> m_plugin;
  FlTextureRegistrar *m_textureRegister;
  int64_t m_window;
};

G_DEFINE_TYPE(WebviewCefPlugin, webview_cef_plugin, g_object_get_type())

std::unordered_map<int64_t, std::shared_ptr<webview_cef::WebviewPlugin>> webviewPlugins;

namespace {

// One queued native->Dart call, owning its arguments until the platform thread
// drains it.
struct PendingInvoke
{
  FlMethodChannel *channel;  // owned ref
  std::string method;
  FlValue *args;             // owned ref
};

// Weak handle to the method channel, owned by the invoke callback.
//
// The channel holds the only strong ref to the plugin (see the method-call
// handler in register_with_registrar), so the callback must not hold a strong
// ref back: that cycle would keep the channel alive forever, and with it the
// plugin, so webview_cef_plugin_dispose — and the stopCEF()/CefShutdown() it
// runs — would never happen at engine teardown. GWeakRef hands out a strong
// ref only while the channel is still alive, and is safe to read from the CEF
// UI thread.
struct ChannelWeakRef
{
  explicit ChannelWeakRef(FlMethodChannel *channel) { g_weak_ref_init(&ref, channel); }
  ~ChannelWeakRef() { g_weak_ref_clear(&ref); }
  ChannelWeakRef(const ChannelWeakRef &) = delete;
  ChannelWeakRef &operator=(const ChannelWeakRef &) = delete;
  GWeakRef ref;
};

// Drains one queued call. Runs on the platform thread via the GLib main loop.
gboolean invoke_on_platform_thread(gpointer data)
{
  PendingInvoke *pending = static_cast<PendingInvoke *>(data);
  fl_method_channel_invoke_method(pending->channel, pending->method.c_str(),
                                  pending->args, NULL, NULL, NULL);
  fl_value_unref(pending->args);
  g_object_unref(pending->channel);
  delete pending;
  return G_SOURCE_REMOVE;
}

}  // namespace

// Registered textures, reused from one browser to the next.
//
// A texture cannot be freed when its browser closes: Flutter's raster thread
// may still be uploading from it and gives no signal when it is done, and its
// GL texture can only be deleted on that thread. Reusing them caps the memory
// at the most browsers that were ever open at once.
class TexturePool
{
public:
  explicit TexturePool(FlTextureRegistrar *registrar)
      : registrar_(FL_TEXTURE_REGISTRAR(g_object_ref(registrar))) {}

  ~TexturePool()
  {
    for (WebviewCefTexture *texture : idle_)
    {
      fl_texture_registrar_unregister_texture(registrar_, FL_TEXTURE(texture));
    }
    g_object_unref(registrar_);
  }

  TexturePool(const TexturePool &) = delete;
  TexturePool &operator=(const TexturePool &) = delete;

  // Called on the CEF UI thread, where browsers are created.
  WebviewCefTexture *acquire()
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (idle_.empty())
    {
      WebviewCefTexture *texture = webview_cef_texture_new();
      fl_texture_registrar_register_texture(registrar_, FL_TEXTURE(texture));
      return texture;
    }
    WebviewCefTexture *texture = idle_.back();
    idle_.pop_back();
    webview_cef_texture_clear(texture);
    markFrameAvailable(texture);
    return texture;
  }

  // Called on the thread that drops the last use of a renderer: the platform
  // thread, or the CEF UI thread when the browser was closed during a paint.
  void release(WebviewCefTexture *texture)
  {
    webview_cef_texture_clear(texture);
    std::lock_guard<std::mutex> lock(mutex_);
    idle_.push_back(texture);
  }

  void markFrameAvailable(WebviewCefTexture *texture)
  {
    fl_texture_registrar_mark_texture_frame_available(registrar_, FL_TEXTURE(texture));
  }

private:
  FlTextureRegistrar *registrar_;  // owned ref
  std::mutex mutex_;
  std::vector<WebviewCefTexture *> idle_;  // guarded by mutex_
};

class WebviewTextureRenderer : public webview_cef::WebviewTexture
{
public:
  explicit WebviewTextureRenderer(std::shared_ptr<TexturePool> pool)
      : pool_(std::move(pool)), texture_(pool_->acquire())
  {
    textureId = (int64_t)texture_;
  }

  virtual ~WebviewTextureRenderer() { pool_->release(texture_); }

  virtual void onFrame(const void *buffer, int32_t width, int32_t height) override
  {
    if (buffer == nullptr || width <= 0 || height <= 0)
    {
      return;
    }
    webview_cef_texture_paint(texture_, buffer, width, height);
    pool_->markFrameAvailable(texture_);
  }

private:
  std::shared_ptr<TexturePool> pool_;
  WebviewCefTexture *texture_;
};

static FlValue *encode_wavlue_to_flvalue(WValue *args)
{
  WValueType type = webview_value_get_type(args);
  switch (type)
  {
  case Webview_Value_Type_Bool:
    return fl_value_new_bool(webview_value_get_bool(args));
  case Webview_Value_Type_Int:
    return fl_value_new_int(webview_value_get_int(args));
  case Webview_Value_Type_Float:
    return fl_value_new_float(webview_value_get_float(args));
  case Webview_Value_Type_Double:
    return fl_value_new_float(webview_value_get_double(args));
  case Webview_Value_Type_String:
    return fl_value_new_string(webview_value_get_string(args));
  case Webview_Value_Type_Uint8_List:
  {
    size_t len = webview_value_get_len(args);
    const uint8_t *val = webview_value_get_uint8_list(args);
    return fl_value_new_uint8_list(val, len);
  }
  case Webview_Value_Type_Int32_List:
  {
    size_t len = webview_value_get_len(args);
    const int32_t *val = webview_value_get_int32_list(args);
    return fl_value_new_int32_list(val, len);
  }
  case Webview_Value_Type_Int64_List:
  {
    size_t len = webview_value_get_len(args);
    const int64_t *val = webview_value_get_int64_list(args);
    return fl_value_new_int64_list(val, len);
  }
  case Webview_Value_Type_Float_List:
  {
    size_t len = webview_value_get_len(args);
    const float *val = webview_value_get_float_list(args);
    return fl_value_new_float32_list(val, len);
  }
  case Webview_Value_Type_Double_List:
  {
    size_t len = webview_value_get_len(args);
    const double *val = webview_value_get_double_list(args);
    return fl_value_new_float_list(val, len);
  }
  case Webview_Value_Type_List:
  {
    FlValue *ret = fl_value_new_list();
    size_t len = webview_value_get_len(args);
    for (size_t i = 0; i < len; i++)
    {
      FlValue *val = encode_wavlue_to_flvalue(webview_value_get_list_value(args, i));
      fl_value_append(ret, val);
      fl_value_unref(val);
    }
    return ret;
  }
  case Webview_Value_Type_Map:
  {
    FlValue *ret = fl_value_new_map();
    size_t len = webview_value_get_len(args);
    for (size_t i = 0; i < len; i++)
    {
      FlValue *key = encode_wavlue_to_flvalue(webview_value_get_key(args, i));
      FlValue *val = encode_wavlue_to_flvalue(webview_value_get_value(args, i));
      fl_value_set(ret, key, val);
      fl_value_unref(key);
      fl_value_unref(val);
    }
    return ret;
  }
  default:
    return fl_value_new_null();
  }
}

static WValue *encode_flvalue_to_wvalue(FlValue *args)
{
  FlValueType argsType = fl_value_get_type(args);
  switch (argsType)
  {
  case FL_VALUE_TYPE_BOOL:
    return webview_value_new_bool(fl_value_get_bool(args));
  case FL_VALUE_TYPE_INT:
    return webview_value_new_int(fl_value_get_int(args));
  case FL_VALUE_TYPE_FLOAT:
    return webview_value_new_double(fl_value_get_float(args));
  case FL_VALUE_TYPE_STRING:
    return webview_value_new_string(fl_value_get_string(args));
  case FL_VALUE_TYPE_UINT8_LIST:
  {
    size_t len = fl_value_get_length(args);
    const uint8_t *val = fl_value_get_uint8_list(args);
    return webview_value_new_uint8_list(val, len);
  }
  case FL_VALUE_TYPE_INT32_LIST:
  {
    size_t len = fl_value_get_length(args);
    const int32_t *val = fl_value_get_int32_list(args);
    return webview_value_new_int32_list(val, len);
  }
  case FL_VALUE_TYPE_INT64_LIST:
  {
    size_t len = fl_value_get_length(args);
    const int64_t *val = fl_value_get_int64_list(args);
    return webview_value_new_int64_list(val, len);
  }
  case FL_VALUE_TYPE_FLOAT32_LIST:
  {
    size_t len = fl_value_get_length(args);
    const float *val = fl_value_get_float32_list(args);
    return webview_value_new_float_list(val, len);
  }
  case FL_VALUE_TYPE_FLOAT_LIST:
  {
    size_t len = fl_value_get_length(args);
    const double *val = fl_value_get_float_list(args);
    return webview_value_new_double_list(val, len);
  }
  case FL_VALUE_TYPE_LIST:
  {
    WValue *ret = webview_value_new_list();
    size_t len = fl_value_get_length(args);
    for (size_t i = 0; i < len; i++)
    {
      WValue *item = encode_flvalue_to_wvalue(fl_value_get_list_value(args, i));
      webview_value_append(ret, item);
      webview_value_unref(item);
    }
    return ret;
  }
  case FL_VALUE_TYPE_MAP:
  {
    WValue *ret = webview_value_new_map();
    size_t len = fl_value_get_length(args);
    for (size_t i = 0; i < len; i++)
    {
      WValue *key = encode_flvalue_to_wvalue(fl_value_get_map_key(args, i));
      WValue *val = encode_flvalue_to_wvalue(fl_value_get_map_value(args, i));
      webview_value_set(ret, key, val);
      webview_value_unref(key);
      webview_value_unref(val);
    }
    return ret;
  }
  default:
    return webview_value_new_null();
  }
}

// Called when a method call is received from Flutter.
static void webview_cef_plugin_handle_method_call(
    WebviewCefPlugin *self,
    FlMethodCall *method_call)
{
  const gchar *method = fl_method_call_get_name(method_call);
  WValue *encodeArgs = encode_flvalue_to_wvalue(fl_method_call_get_args(method_call));
  g_object_ref(method_call);
  self->m_plugin->HandleMethodCall(method, encodeArgs, [=](int ret, WValue *responseArgs){
    if (ret > 0){
      fl_method_call_respond_success(method_call, encode_wavlue_to_flvalue(responseArgs), nullptr);
    }
    else if (ret < 0){
      fl_method_call_respond_error(method_call, "error", "error", encode_wavlue_to_flvalue(responseArgs), nullptr);
    }
    else{
      fl_method_call_respond_not_implemented(method_call, nullptr);
    }
    g_object_unref(method_call); 
  });
  webview_value_unref(encodeArgs);
}

static void webview_cef_plugin_dispose(GObject *object)
{
  webviewPlugins.erase(WEBVIEW_CEF_PLUGIN(object)->m_window);
  WEBVIEW_CEF_PLUGIN(object)->m_plugin = nullptr; 
  if(webviewPlugins.empty()){
    webview_cef::stopCEF();
  }
  G_OBJECT_CLASS(webview_cef_plugin_parent_class)->dispose(object);
}

static void webview_cef_plugin_class_init(WebviewCefPluginClass *klass)
{
  G_OBJECT_CLASS(klass)->dispose = webview_cef_plugin_dispose;
}

static void webview_cef_plugin_init(WebviewCefPlugin *self) {
  self->m_plugin = std::make_shared<webview_cef::WebviewPlugin>();
}

static void method_call_cb(FlMethodChannel *channel, FlMethodCall *method_call,
                           gpointer user_data)
{
  WebviewCefPlugin *plugin = WEBVIEW_CEF_PLUGIN(user_data);
  webview_cef_plugin_handle_method_call(plugin, method_call);
}

void webview_cef_plugin_register_with_registrar(FlPluginRegistrar *registrar)
{
  WebviewCefPlugin *plugin = WEBVIEW_CEF_PLUGIN(
      g_object_new(webview_cef_plugin_get_type(), nullptr));

  plugin->m_window = int64_t(fl_plugin_registrar_get_view(registrar));
  webviewPlugins.emplace(plugin->m_window, plugin->m_plugin);

  plugin->m_textureRegister = fl_plugin_registrar_get_texture_registrar(registrar);

  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  g_autoptr(FlMethodChannel) channel =
      fl_method_channel_new(fl_plugin_registrar_get_messenger(registrar),
                            "webview_cef",
                            FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(channel, method_call_cb,
                                            g_object_ref(plugin),
                                            g_object_unref);

  // The lambda outlives this function, and |channel| is a g_autoptr dropped
  // when we return — but it must not take a ref of its own; see ChannelWeakRef.
  // The channel itself stays alive because the messenger holds a ref to it for
  // as long as its handler is registered.
  auto channel_ref = std::make_shared<ChannelWeakRef>(channel);

  plugin->m_plugin->setInvokeMethodFunc([channel_ref](std::string method, WValue *arguments) {
    // NULL once the engine has torn the channel down.
    FlMethodChannel *chan = FL_METHOD_CHANNEL(g_weak_ref_get(&channel_ref->ref));
    if (chan == nullptr) {
      return;
    }

    FlValue *args = encode_wavlue_to_flvalue(arguments);

    // CEF is initialised with multi_threaded_message_loop, so every handler
    // callback (onLoadEnd, onConsoleMessage, ...) arrives on the CEF UI
    // thread. Flutter requires platform channels be used from the platform
    // thread only; calling straight through here is what produces "sent a
    // message from native to Flutter on a non-platform thread" and risks data
    // loss or a crash. Hop via the GLib main loop, which the Flutter Linux
    // embedder runs on the platform thread.
    //
    // At G_PRIORITY_DEFAULT rather than g_idle_add's G_PRIORITY_DEFAULT_IDLE,
    // which sits below GDK_PRIORITY_REDRAW: an off-screen browser painting
    // continuously keeps the redraw source ready on every iteration and would
    // starve these callbacks, including the JS channel replies a page is
    // awaiting.
    PendingInvoke *pending = new PendingInvoke{chan, std::move(method), args};
    g_idle_add_full(G_PRIORITY_DEFAULT, invoke_on_platform_thread, pending, nullptr);
  });

  auto texturePool = std::make_shared<TexturePool>(plugin->m_textureRegister);
  plugin->m_plugin->setCreateTextureFunc([texturePool]() {
    return std::make_shared<WebviewTextureRenderer>(texturePool);
  });

  g_object_unref(plugin);
}

FLUTTER_PLUGIN_EXPORT int initCEFProcesses(int argc, char **argv)
{
  CefMainArgs main_args(argc, argv);
  return webview_cef::initCEFProcesses(main_args);
}

FLUTTER_PLUGIN_EXPORT gboolean processKeyEventForCEF(GtkWidget *widget, GdkEventKey *event, gpointer data)
{
  int64_t _id = int64_t(widget);
  if (webviewPlugins.find(_id) != webviewPlugins.end() && webviewPlugins[_id]->getAnyBrowserFocused())
  {
    CefKeyEvent key_event;
    KeyboardCode windows_key_code = GdkEventToWindowsKeyCode(event);
    key_event.windows_key_code =
        GetWindowsKeyCodeWithoutLocation(windows_key_code);
    key_event.native_key_code = event->hardware_keycode;

    key_event.modifiers = GetCefStateModifiers(event->state);
    if (event->keyval >= GDK_KP_Space && event->keyval <= GDK_KP_9)
    {
      key_event.modifiers |= EVENTFLAG_IS_KEY_PAD;
    }
    if (key_event.modifiers & EVENTFLAG_ALT_DOWN)
    {
      key_event.is_system_key = true;
    }

    if (windows_key_code == VKEY_RETURN)
    {
      // We need to treat the enter key as a key press of character \r.  This
      // is apparently just how webkit handles it and what it expects.
      key_event.unmodified_character = '\r';
    }
    else if((windows_key_code == KeyboardCode::VKEY_V) && (key_event.modifiers & EVENTFLAG_CONTROL_DOWN) && (event->type == GDK_KEY_PRESS)){
      //try to fix copy request freeze process problem(flutter engine will send a copy request when ctrl+v pressed)
      int res = 0;
      if(system("xclip -o -sel clipboard | xclip -i -sel clipboard  &>/dev/null") == 0){
        res = system("xclip -o -sel clipboard | xclip -i &>/dev/null");
      }
      // Suppress unused variable warning
      (void)res;
    }
    else {
      // FIXME: fix for non BMP chars
      key_event.unmodified_character =
          static_cast<int>(gdk_keyval_to_unicode(event->keyval));
    }

    // If ctrl key is pressed down, then control character shall be input.
    if (key_event.modifiers & EVENTFLAG_CONTROL_DOWN)
    {
      key_event.character = GetControlCharacter(
          windows_key_code, key_event.modifiers & EVENTFLAG_SHIFT_DOWN);
    }
    else
    {
      key_event.character = key_event.unmodified_character;
    }
    if (event->type == GDK_KEY_PRESS)
    {
      key_event.type = KEYEVENT_RAWKEYDOWN;
      webviewPlugins[_id]->sendKeyEvent(key_event);
      key_event.type = KEYEVENT_CHAR;
    }
    else
    {
      key_event.type = KEYEVENT_KEYUP;
    }
    webviewPlugins[_id]->sendKeyEvent(key_event);

    return TRUE;
  }
  // processKeyEventForFlutter need return FALSE
  return FALSE;
}
