// Copyright 2021 Sony Group Corporation. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "gst_video_player.h"

#include <iostream>

GstVideoPlayer::GstVideoPlayer(
    const std::string& uri, std::unique_ptr<VideoPlayerStreamHandler> handler)
    : stream_handler_(std::move(handler)) {
  gst_.pipeline = nullptr;
  gst_.playbin = nullptr;
  gst_.video_convert = nullptr;
  gst_.video_sink = nullptr;
  gst_.output = nullptr;
  gst_.pre_convert_queue = nullptr;
  gst_.bus = nullptr;
  gst_.buffer = nullptr;

  uri_ = ParseUri(uri);
  if (!CreatePipeline()) {
    std::cerr << "Failed to create a pipeline" << std::endl;
    DestroyPipeline();
    return;
  }
}

GstVideoPlayer::~GstVideoPlayer() {
#ifdef USE_EGL_IMAGE_DMABUF
  UnrefEGLImage();
#endif  // USE_EGL_IMAGE_DMABUF
  if (cached_handoff_caps_) {
    gst_caps_unref(cached_handoff_caps_);
    cached_handoff_caps_ = nullptr;
  }
  Stop();
  DestroyPipeline();
}

// static
void GstVideoPlayer::GstLibraryLoad() { gst_init(NULL, NULL); }

// static
void GstVideoPlayer::GstLibraryUnload() { gst_deinit(); }

bool GstVideoPlayer::Init() {
  if (!gst_.pipeline) {
    return false;
  }

  // Prerolls before getting information from the pipeline.
  if (!Preroll()) {
    DestroyPipeline();
    return false;
  }

  // Sets internal video size and buffer.
  GetVideoSize(width_, height_);
  std::cerr << "[GstVideoPlayer::Init] GetVideoSize returned: "
            << width_ << "x" << height_ << std::endl;

  // Live sources (RTSP) return GST_STATE_CHANGE_NO_PREROLL during Preroll(),
  // so caps are not available until PLAYING. Default to 1920x1080; the
  // HandoffHandler will resize the pixel buffer once real caps arrive.
  if (width_ <= 0 || height_ <= 0) {
    std::cerr << "[GstVideoPlayer::Init] Defaulting to 1920x1080 (live source)"
              << std::endl;
    width_ = 1920;
    height_ = 1080;
  }

  pixels_.reset(new uint32_t[width_ * height_]);
  std::cerr << "[GstVideoPlayer::Init] Pixel buffer allocated: "
            << width_ << "x" << height_ << std::endl;

  stream_handler_->OnNotifyInitialized();

  return true;
}

bool GstVideoPlayer::Play() {
  if (gst_element_set_state(gst_.pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Failed to change the state to PLAYING" << std::endl;
    return false;
  }

  stream_handler_->OnNotifyPlaying(true);
  return true;
}

bool GstVideoPlayer::Pause() {
  if (gst_element_set_state(gst_.pipeline, GST_STATE_PAUSED) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Failed to change the state to PAUSED" << std::endl;
    return false;
  }

  stream_handler_->OnNotifyPlaying(false);
  return true;
}

bool GstVideoPlayer::Stop() {
  if (gst_element_set_state(gst_.pipeline, GST_STATE_READY) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Failed to change the state to READY" << std::endl;
    return false;
  }

  stream_handler_->OnNotifyPlaying(false);
  return true;
}

bool GstVideoPlayer::SetVolume(double volume) {
  if (!gst_.playbin) {
    return false;
  }

  volume_ = volume;
  g_object_set(gst_.playbin, "volume", volume, NULL);
  return true;
}

bool GstVideoPlayer::SetPlaybackRate(double rate) {
  if (!gst_.playbin) {
    return false;
  }

  if (rate <= 0) {
    std::cerr << "Rate " << rate << " is not supported" << std::endl;
    return false;
  }

  auto position = GetCurrentPosition();
  if (position < 0) {
    return false;
  }

  if (!gst_element_seek(gst_.pipeline, rate, GST_FORMAT_TIME,
                        GST_SEEK_FLAG_FLUSH, GST_SEEK_TYPE_SET,
                        position * GST_MSECOND, GST_SEEK_TYPE_SET,
                        GST_CLOCK_TIME_NONE)) {
    std::cerr << "Failed to set playback rate to " << rate
              << " (gst_element_seek failed)" << std::endl;
    return false;
  }

  playback_rate_ = rate;
  mute_ = (rate < 0.5 || rate > 2);
  g_object_set(gst_.playbin, "mute", mute_, NULL);

  return true;
}

bool GstVideoPlayer::SetSeek(int64_t position) {
  auto nanosecond = position * 1000 * 1000;
  if (!gst_element_seek(
          gst_.pipeline, playback_rate_, GST_FORMAT_TIME,
          (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
          GST_SEEK_TYPE_SET, nanosecond, GST_SEEK_TYPE_SET,
          GST_CLOCK_TIME_NONE)) {
    std::cerr << "Failed to seek " << nanosecond << std::endl;
    return false;
  }
  return true;
}

int64_t GstVideoPlayer::GetDuration() {
  GstFormat fmt = GST_FORMAT_TIME;
  gint64 duration_msec;
  if (!gst_element_query_duration(gst_.pipeline, fmt, &duration_msec)) {
    std::cerr << "Failed to get duration" << std::endl;
    return -1;
  }
  duration_msec /= GST_MSECOND;
  return duration_msec;
}

int64_t GstVideoPlayer::GetCurrentPosition() {
  gint64 position = 0;

  // Sometimes we get an error when playing streaming videos.
  if (!gst_element_query_position(gst_.pipeline, GST_FORMAT_TIME, &position)) {
    std::cerr << "Failed to get current position" << std::endl;
    return -1;
  }

  // TODO: We need to handle this code in the proper plase.
  // The VideoPlayer plugin doesn't have a main loop, so EOS message
  // received from GStreamer cannot be processed directly in a callback
  // function. This is because the event channel message of playback complettion
  // needs to be thrown in the main thread.
  {
    std::unique_lock<std::mutex> lock(mutex_event_completed_);
    if (is_completed_) {
      is_completed_ = false;
      lock.unlock();

      if (auto_repeat_) {
        SetSeek(0);
      } else {
        stream_handler_->OnNotifyCompleted();
      }
    }
  }

  return position / GST_MSECOND;
}

#ifdef USE_EGL_IMAGE_DMABUF
void* GstVideoPlayer::GetEGLImage(void* egl_display, void* egl_context) {
  static int call_count = 0;
  call_count++;

  std::shared_lock<std::shared_mutex> lock(mutex_buffer_);
  if (!gst_.buffer) {
    return nullptr;
  }

  GstMemory* memory = gst_buffer_peek_memory(gst_.buffer, 0);
  if (gst_is_dmabuf_memory(memory)) {
    if (call_count <= 3) {
      std::cerr << "[GetEGLImage] call " << call_count
                << " — DMA-BUF detected, fd="
                << gst_dmabuf_memory_get_fd(memory) << std::endl;
    }

    if (gst_egl_image_) {
      gst_egl_image_unref(gst_egl_image_);
      gst_egl_image_ = NULL;
    }

    if (!gst_gl_display_egl_ || cached_egl_display_ != egl_display ||
        !gst_gl_ctx_ || cached_egl_context_ != egl_context) {
      if (gst_gl_ctx_) {
        gst_object_unref(gst_gl_ctx_);
        gst_gl_ctx_ = NULL;
      }
      if (gst_gl_display_egl_) {
        gst_object_unref(gst_gl_display_egl_);
        gst_gl_display_egl_ = NULL;
      }

      gst_gl_display_egl_ = gst_gl_display_egl_new_with_egl_display(
          reinterpret_cast<gpointer>(egl_display));
      gst_gl_ctx_ = gst_gl_context_new_wrapped(
          GST_GL_DISPLAY_CAST(gst_gl_display_egl_),
          reinterpret_cast<guintptr>(egl_context), GST_GL_PLATFORM_EGL,
          GST_GL_API_GLES2);
      gst_gl_context_activate(gst_gl_ctx_, TRUE);
      cached_egl_display_ = egl_display;
      cached_egl_context_ = egl_context;
    }

    gint fd = gst_dmabuf_memory_get_fd(memory);
    gst_egl_image_ =
        gst_egl_image_from_dmabuf(gst_gl_ctx_, fd, &gst_video_info_, 0, 0);
    return reinterpret_cast<void*>(gst_egl_image_get_image(gst_egl_image_));
  }

  if (call_count <= 5 || call_count % 200 == 0) {
    std::cerr << "[GetEGLImage] call " << call_count
              << " — buffer is NOT DMA-BUF memory, zero-copy disabled"
              << std::endl;
  }
  return nullptr;
}

void GstVideoPlayer::UnrefEGLImage() {
  if (gst_egl_image_) {
    gst_egl_image_unref(gst_egl_image_);
    gst_egl_image_ = NULL;
  }
  if (gst_gl_ctx_) {
    gst_object_unref(gst_gl_ctx_);
    gst_gl_ctx_ = NULL;
  }
  if (gst_gl_display_egl_) {
    gst_object_unref(gst_gl_display_egl_);
    gst_gl_display_egl_ = NULL;
  }
  cached_egl_display_ = nullptr;
  cached_egl_context_ = nullptr;
}
#endif  // USE_EGL_IMAGE_DMABUF

const uint8_t* GstVideoPlayer::GetFrameBuffer() {
  static int call_count = 0;
  call_count++;
  std::shared_lock<std::shared_mutex> lock(mutex_buffer_);
  if (!gst_.buffer) {
    if (call_count <= 5 || call_count % 200 == 0) {
      std::cerr << "[GetFrameBuffer] call " << call_count
                << " — NO BUFFER" << std::endl;
    }
    return nullptr;
  }

  const uint32_t pixel_bytes = width_ * height_ * 4;
  if (call_count <= 5 || call_count % 200 == 0) {
    std::cerr << "[GetFrameBuffer] call " << call_count
              << " — " << width_ << "x" << height_
              << " extracting " << pixel_bytes << " bytes from buf_size="
              << gst_buffer_get_size(gst_.buffer) << std::endl;
  }
  gst_buffer_extract(gst_.buffer, 0, pixels_.get(), pixel_bytes);
  return reinterpret_cast<const uint8_t*>(pixels_.get());
}

// static
void GstVideoPlayer::OnRtspPadAdded(GstElement* /*src*/, GstPad* new_pad,
                                    gpointer user_data) {
  auto* new_pad_caps = gst_pad_get_current_caps(new_pad);
  if (!new_pad_caps) {
    new_pad_caps = gst_pad_query_caps(new_pad, NULL);
  }

  auto* caps_str = gst_caps_to_string(new_pad_caps);
  std::cerr << "[OnRtspPadAdded] pad=" << GST_PAD_NAME(new_pad)
            << " caps=" << caps_str << std::endl;
  g_free(caps_str);

  auto* structure = gst_caps_get_structure(new_pad_caps, 0);
  const gchar* media = gst_structure_get_string(structure, "media");
  if (!media || g_strcmp0(media, "video") != 0) {
    std::cerr << "[OnRtspPadAdded] Skipping non-video pad (media="
              << (media ? media : "null") << ")" << std::endl;
    gst_caps_unref(new_pad_caps);
    return;
  }
  gst_caps_unref(new_pad_caps);

  auto* decodebin = GST_ELEMENT(user_data);
  auto* sink_pad = gst_element_get_static_pad(decodebin, "sink");
  if (sink_pad && !gst_pad_is_linked(sink_pad)) {
    auto ret = gst_pad_link(new_pad, sink_pad);
    std::cerr << "[OnRtspPadAdded] link to decodebin: " << ret
              << " (0=OK)" << std::endl;
  }
  if (sink_pad) {
    gst_object_unref(sink_pad);
  }
}

// static
void GstVideoPlayer::OnDecodebinPadAdded(GstElement* /*src*/, GstPad* new_pad,
                                          gpointer user_data) {
  auto* new_pad_caps = gst_pad_get_current_caps(new_pad);
  if (!new_pad_caps) {
    return;
  }

  auto* caps_str = gst_caps_to_string(new_pad_caps);
  std::cerr << "[OnDecodebinPadAdded] pad=" << GST_PAD_NAME(new_pad)
            << " caps=" << caps_str << std::endl;
  g_free(caps_str);

  auto* structure = gst_caps_get_structure(new_pad_caps, 0);
  const gchar* name = gst_structure_get_name(structure);
  if (!g_str_has_prefix(name, "video/x-raw")) {
    std::cerr << "[OnDecodebinPadAdded] Skipping non-video pad ("
              << name << ")" << std::endl;
    gst_caps_unref(new_pad_caps);
    return;
  }
  gst_caps_unref(new_pad_caps);

  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  auto* target = self->gst_.pre_convert_queue
                     ? self->gst_.pre_convert_queue
                     : self->gst_.video_convert;
  auto* sink_pad = gst_element_get_static_pad(target, "sink");
  if (sink_pad && !gst_pad_is_linked(sink_pad)) {
    auto ret = gst_pad_link(new_pad, sink_pad);
    std::cerr << "[OnDecodebinPadAdded] link to "
              << GST_ELEMENT_NAME(target) << ": " << ret
              << " (0=OK)" << std::endl;
  }
  if (sink_pad) {
    gst_object_unref(sink_pad);
  }
}

// static
void GstVideoPlayer::OnDeepElementAdded(GstBin* /*bin*/, GstBin* /*sub_bin*/,
                                         GstElement* element,
                                         gpointer /*user_data*/) {
  auto* factory = gst_element_get_factory(element);
  if (!factory) {
    return;
  }
  const gchar* factory_name =
      gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
  if (g_strcmp0(factory_name, "vpudec") == 0) {
#ifdef USE_EGL_IMAGE_DMABUF
    std::cerr << "[OnDeepElementAdded] vpudec: keeping use-vpu-memory=true "
                 "(DMA-BUF zero-copy path)" << std::endl;
#else
    std::cerr << "[OnDeepElementAdded] Configuring vpudec: use-vpu-memory=false"
              << std::endl;
    g_object_set(element, "use-vpu-memory", FALSE, NULL);
#endif
  }

  // Minimize buffering in decodebin's internal queues
  if (g_strcmp0(factory_name, "multiqueue") == 0 ||
      g_strcmp0(factory_name, "queue") == 0 ||
      g_strcmp0(factory_name, "queue2") == 0) {
    std::cerr << "[OnDeepElementAdded] Configuring " << factory_name
              << " for low latency" << std::endl;
    g_object_set(element,
                 "max-size-buffers", 1,
                 "max-size-bytes", 0,
                 "max-size-time", (guint64)0,
                 NULL);
  }
}

bool GstVideoPlayer::CreatePipeline() {
  gst_.pipeline = gst_pipeline_new("pipeline");
  if (!gst_.pipeline) {
    std::cerr << "Failed to create a pipeline" << std::endl;
    return false;
  }
  gst_.bus = gst_pipeline_get_bus(GST_PIPELINE(gst_.pipeline));
  if (!gst_.bus) {
    std::cerr << "Failed to create a bus" << std::endl;
    return false;
  }
  gst_bus_set_sync_handler(gst_.bus, HandleGstMessage, this, NULL);

  gst_.video_convert =
      gst_element_factory_make("imxvideoconvert_g2d", "videoconvert");
  if (!gst_.video_convert) {
    std::cerr << "[CreatePipeline] imxvideoconvert_g2d not available, falling "
                 "back to software videoconvert"
              << std::endl;
    gst_.video_convert =
        gst_element_factory_make("videoconvert", "videoconvert");
  } else {
    std::cerr << "[CreatePipeline] Using imxvideoconvert_g2d for color convert"
              << std::endl;
  }
  gst_.video_sink = gst_element_factory_make("fakesink", "videosink");
  if (!gst_.video_convert || !gst_.video_sink) {
    std::cerr << "Failed to create video output elements" << std::endl;
    return false;
  }

  const bool is_rtsp = (uri_.rfind("rtsp://", 0) == 0);
  g_object_set(G_OBJECT(gst_.video_sink), "sync", is_rtsp ? FALSE : TRUE,
               "qos", FALSE, NULL);
  g_object_set(G_OBJECT(gst_.video_sink), "signal-handoffs", TRUE, NULL);
  g_signal_connect(G_OBJECT(gst_.video_sink), "handoff",
                   G_CALLBACK(HandoffHandler), this);

  if (is_rtsp) {
    return CreateRtspPipeline();
  }
  return CreatePlaybinPipeline();
}

bool GstVideoPlayer::CreateRtspPipeline() {
  auto* rtspsrc = gst_element_factory_make("rtspsrc", "source");
  auto* decodebin = gst_element_factory_make("decodebin", "decodebin");

  gst_.pre_convert_queue = gst_element_factory_make("queue", "pre_convert_queue");

  if (!rtspsrc || !decodebin || !gst_.pre_convert_queue) {
    std::cerr << "Failed to create RTSP pipeline elements" << std::endl;
    return false;
  }

  g_object_set(rtspsrc,
               "location", uri_.c_str(),
               "latency", 100,
               "drop-on-latency", TRUE,
               "do-retransmission", FALSE,
               NULL);

  // Leaky queue BEFORE videoconvert: when the slow NV12→RGBA conversion
  // can't keep up with the decoder, drop old decoded frames so we always
  // convert the freshest one.
  g_object_set(gst_.pre_convert_queue,
               "max-size-buffers", 1,
               "max-size-bytes", 0,
               "max-size-time", (guint64)0,
               "leaky", 2,  // GST_QUEUE_LEAK_DOWNSTREAM — drop oldest
               NULL);

  gst_bin_add_many(GST_BIN(gst_.pipeline), rtspsrc, decodebin,
                   gst_.pre_convert_queue, gst_.video_convert,
                   gst_.video_sink, NULL);

  auto* caps = gst_caps_from_string("video/x-raw,format=RGBA");
  bool link_ok =
      gst_element_link(gst_.pre_convert_queue, gst_.video_convert) &&
      gst_element_link_filtered(gst_.video_convert, gst_.video_sink, caps);
  gst_caps_unref(caps);
  if (!link_ok) {
    std::cerr << "Failed to link queue -> videoconvert -> fakesink" << std::endl;
    return false;
  }

  g_signal_connect(rtspsrc, "pad-added", G_CALLBACK(OnRtspPadAdded), decodebin);
  g_signal_connect(decodebin, "pad-added", G_CALLBACK(OnDecodebinPadAdded), this);
  g_signal_connect(decodebin, "deep-element-added",
                   G_CALLBACK(OnDeepElementAdded), NULL);

  std::cerr << "[GstVideoPlayer] Created RTSP pipeline (rtspsrc + decodebin "
               "+ leaky queue before videoconvert)" << std::endl;
  return true;
}

bool GstVideoPlayer::CreatePlaybinPipeline() {
  gst_.playbin = gst_element_factory_make("playbin", "playbin");
  if (!gst_.playbin) {
    std::cerr << "Failed to create playbin" << std::endl;
    return false;
  }

  gst_.output = gst_bin_new("output");
  if (!gst_.output) {
    std::cerr << "Failed to create output bin" << std::endl;
    return false;
  }

  gst_bin_add_many(GST_BIN(gst_.output), gst_.video_convert, gst_.video_sink,
                   NULL);

  auto* caps = gst_caps_from_string("video/x-raw,format=RGBA");
  auto link_ok =
      gst_element_link_filtered(gst_.video_convert, gst_.video_sink, caps);
  gst_caps_unref(caps);
  if (!link_ok) {
    std::cerr << "Failed to link output bin elements" << std::endl;
    return false;
  }

  auto* sinkpad = gst_element_get_static_pad(gst_.video_convert, "sink");
  auto* ghost_sinkpad = gst_ghost_pad_new("sink", sinkpad);
  gst_pad_set_active(ghost_sinkpad, TRUE);
  gst_element_add_pad(gst_.output, ghost_sinkpad);
  gst_object_unref(sinkpad);

  g_object_set(gst_.playbin, "uri", uri_.c_str(), NULL);
  g_object_set(gst_.playbin, "video-sink", gst_.output, NULL);
  // GstPlayFlags: default 0x17 (video+audio+text+soft-volume); add
  // GST_PLAY_FLAG_NATIVE_VIDEO (0x40) so playbin avoids extra software
  // conversion before our imxvideoconvert_g2d sink bin where possible.
  g_object_set(gst_.playbin, "flags", 0x17u | 0x40u, NULL);

  gst_bin_add_many(GST_BIN(gst_.pipeline), gst_.playbin, NULL);
  g_signal_connect(gst_.playbin, "deep-element-added",
                   G_CALLBACK(OnDeepElementAdded), NULL);

  return true;
}

bool GstVideoPlayer::Preroll() {
  if (!gst_.pipeline) {
    return false;
  }

  auto result = gst_element_set_state(gst_.pipeline, GST_STATE_PAUSED);
  std::cerr << "[GstVideoPlayer::Preroll] set_state(PAUSED) returned: "
            << result << " (1=SUCCESS, 2=ASYNC, 3=NO_PREROLL)" << std::endl;
  if (result == GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Failed to change the state to PAUSED" << std::endl;
    return false;
  }

  // Waits until the state becomes GST_STATE_PAUSED.
  if (result == GST_STATE_CHANGE_ASYNC) {
    GstState state;
    result =
        gst_element_get_state(gst_.pipeline, &state, NULL, GST_CLOCK_TIME_NONE);
    if (result == GST_STATE_CHANGE_FAILURE) {
      std::cerr << "Failed to get the current state" << std::endl;
      return false;
    }
  }
  return true;
}

void GstVideoPlayer::DestroyPipeline() {
  if (gst_.video_sink) {
    g_object_set(G_OBJECT(gst_.video_sink), "signal-handoffs", FALSE, NULL);
  }

  if (gst_.pipeline) {
    gst_element_set_state(gst_.pipeline, GST_STATE_NULL);
  }

  if (gst_.buffer) {
    gst_buffer_unref(gst_.buffer);
    gst_.buffer = nullptr;
  }

  if (gst_.bus) {
    gst_object_unref(gst_.bus);
    gst_.bus = nullptr;
  }

  if (gst_.pipeline) {
    gst_object_unref(gst_.pipeline);
    gst_.pipeline = nullptr;
  }

  if (gst_.playbin) {
    gst_.playbin = nullptr;
  }

  if (gst_.output) {
    gst_.output = nullptr;
  }

  if (gst_.video_sink) {
    gst_.video_sink = nullptr;
  }

  if (gst_.video_convert) {
    gst_.video_convert = nullptr;
  }

  if (gst_.pre_convert_queue) {
    gst_.pre_convert_queue = nullptr;
  }
}

std::string GstVideoPlayer::ParseUri(const std::string& uri) {
  if (gst_uri_is_valid(uri.c_str())) {
    return uri;
  }

  auto* filename_uri = gst_filename_to_uri(uri.c_str(), NULL);
  if (!filename_uri) {
    std::cerr << "Faild to open " << uri.c_str() << std::endl;
    return uri;
  }
  std::string result_uri(filename_uri);
  g_free(filename_uri);

  return result_uri;
}

void GstVideoPlayer::GetVideoSize(int32_t& width, int32_t& height) {
  if (!gst_.pipeline || !gst_.video_sink) {
    std::cerr
        << "Failed to get video size. The pileline hasn't initialized yet.";
    return;
  }

  auto* sink_pad = gst_element_get_static_pad(gst_.video_sink, "sink");
  if (!sink_pad) {
    std::cerr << "Failed to get a pad";
    return;
  }

  auto* caps = gst_pad_get_current_caps(sink_pad);
  if (!caps) {
    std::cerr << "Failed to get caps" << std::endl;
    gst_object_unref(sink_pad);
    return;
  }

  auto* structure = gst_caps_get_structure(caps, 0);
  if (!structure) {
    std::cerr << "Failed to get a structure" << std::endl;
    gst_caps_unref(caps);
    gst_object_unref(sink_pad);
    return;
  }

  gst_structure_get_int(structure, "width", &width);
  gst_structure_get_int(structure, "height", &height);

#ifdef USE_EGL_IMAGE_DMABUF
  gboolean res = gst_video_info_from_caps(&gst_video_info_, caps);
  if (!res) {
    std::cerr << "Failed to get a gst_video_info" << std::endl;
    gst_caps_unref(caps);
    gst_object_unref(sink_pad);
    return;
  }
#endif  // USE_EGL_IMAGE_DMABUF

  gst_caps_unref(caps);
  gst_object_unref(sink_pad);
}

// static
void GstVideoPlayer::HandoffHandler(GstElement* fakesink, GstBuffer* buf,
                                    GstPad* new_pad, gpointer user_data) {
  static int frame_count = 0;
  frame_count++;
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  auto* caps = gst_pad_get_current_caps(new_pad);
  if (!caps) {
    if (frame_count <= 5 || frame_count % 100 == 0) {
      std::cerr << "[HandoffHandler] frame " << frame_count
                << " NO CAPS, buf_size=" << gst_buffer_get_size(buf)
                << std::endl;
    }
    std::lock_guard<std::shared_mutex> lock(self->mutex_buffer_);
    if (self->gst_.buffer) {
      gst_buffer_unref(self->gst_.buffer);
      self->gst_.buffer = nullptr;
    }
    self->gst_.buffer = gst_buffer_ref(buf);
    self->stream_handler_->OnNotifyFrameDecoded();
    return;
  }
  if (frame_count <= 5 || frame_count % 100 == 0) {
    std::cerr << "[HandoffHandler] frame " << frame_count
              << " HAS CAPS, buf_size=" << gst_buffer_get_size(buf)
              << std::endl;
  }

  bool caps_changed =
      !self->cached_handoff_caps_ ||
      !gst_caps_is_equal(caps, self->cached_handoff_caps_);

  if (caps_changed) {
    std::cerr << "[HandoffHandler] caps changed, re-parsing (frame "
              << frame_count << ")" << std::endl;
    auto* structure = gst_caps_get_structure(caps, 0);

    int width;
    int height;
    gst_structure_get_int(structure, "width", &width);
    gst_structure_get_int(structure, "height", &height);
#ifdef USE_EGL_IMAGE_DMABUF
    gst_video_info_from_caps(&self->gst_video_info_, caps);
#endif
    if (width != self->width_ || height != self->height_) {
      self->width_ = width;
      self->height_ = height;
      self->pixels_.reset(new uint32_t[width * height]);
      std::cout << "Pixel buffer size: width = " << width
                << ", height = " << height << std::endl;
    }
    if (self->cached_handoff_caps_) {
      gst_caps_unref(self->cached_handoff_caps_);
    }
    self->cached_handoff_caps_ = gst_caps_ref(caps);
  }

  gst_caps_unref(caps);

  std::lock_guard<std::shared_mutex> lock(self->mutex_buffer_);
  if (self->gst_.buffer) {
    gst_buffer_unref(self->gst_.buffer);
    self->gst_.buffer = nullptr;
  }
  self->gst_.buffer = gst_buffer_ref(buf);
  self->stream_handler_->OnNotifyFrameDecoded();
}

// static
GstBusSyncReply GstVideoPlayer::HandleGstMessage(GstBus* bus,
                                                 GstMessage* message,
                                                 gpointer user_data) {
  switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_EOS: {
      auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
      std::lock_guard<std::mutex> lock(self->mutex_event_completed_);
      self->is_completed_ = true;
      break;
    }
    case GST_MESSAGE_WARNING: {
      gchar* debug;
      GError* error;
      gst_message_parse_warning(message, &error, &debug);
      g_printerr("WARNING from element %s: %s\n", GST_OBJECT_NAME(message->src),
                 error->message);
      g_printerr("Warning details: %s\n", debug);
      g_free(debug);
      g_error_free(error);
      break;
    }
    case GST_MESSAGE_ERROR: {
      gchar* debug;
      GError* error;
      gst_message_parse_error(message, &error, &debug);
      g_printerr("ERROR from element %s: %s\n", GST_OBJECT_NAME(message->src),
                 error->message);
      g_printerr("Error details: %s\n", debug);
      g_free(debug);
      g_error_free(error);
      break;
    }
    default:
      break;
  }

  gst_message_unref(message);

  return GST_BUS_DROP;
}
