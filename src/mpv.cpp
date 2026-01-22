#include "../include/mpv.hpp"
#include <mpv/client.h>
#include <mpv/render_gl.h>
#include <SDL_opengl.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <time.h>

// Verbose logging macros for mpv.cpp
static bool g_mpv_debug = false;
static void mpv_get_timestamp(char *buf, size_t buf_size) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm *tm_info = localtime(&tv.tv_sec);
    snprintf(buf, buf_size, "%02d:%02d:%02d.%03ld",
        tm_info->tm_hour, tm_info->tm_min, tm_info->tm_sec, tv.tv_usec / 1000);
}

#define MPV_LOG(fmt, ...) do { \
    if(g_mpv_debug) { \
        char _ts[32]; mpv_get_timestamp(_ts, sizeof(_ts)); \
        fprintf(stderr, "[%s][MPV %s:%d] " fmt "\n", _ts, __FILE__, __LINE__, ##__VA_ARGS__); \
        fflush(stderr); \
    } \
} while(0)

#define MPV_ERR(fmt, ...) do { \
    char _ts[32]; mpv_get_timestamp(_ts, sizeof(_ts)); \
    fprintf(stderr, "[%s][MPV ERROR %s:%d] " fmt "\n", _ts, __FILE__, __LINE__, ##__VA_ARGS__); \
    fflush(stderr); \
} while(0)

static bool exec_program_daemonized(const char **args) {
    /* 1 argument */
    if(args[0] == nullptr)
        return false;

    pid_t pid = vfork();
    if(pid == -1) {
        perror("Failed to vfork");
        return false;
    } else if(pid == 0) { /* child */
        setsid();
        signal(SIGHUP, SIG_IGN);

        // Daemonize child to make the parent the init process which will reap the zombie child
        pid_t second_child = vfork();
        if(second_child == 0) { // child
            execvp(args[0], (char* const*)args);
            perror("execvp");
            _exit(127);
        } else if(second_child != -1) {
            // TODO:
            _exit(0);
        }
    } else { /* parent */
        waitpid(pid, nullptr, 0); 
    }

    return true;
}

static void show_notification(const char *title, const char *msg, const char *urgency) {
    const char *args[] = { "notify-send", "-a", "vr-video-player", "-t", "10000", "-u", urgency, "--", title, msg, NULL };
    exec_program_daemonized(args);
}

static void* get_proc_address_mpv(void*, const char *name) {
    return SDL_GL_GetProcAddress(name);
}

static void on_mpv_events(void *ctx) {
    Mpv *mpv = (Mpv*)ctx;
    SDL_Event event;
    event.type = mpv->wakeup_on_mpv_events;
    SDL_PushEvent(&event);
}

static void on_mpv_render_update(void *ctx) {
    Mpv *mpv = (Mpv*)ctx;
    SDL_Event event;
    event.type = mpv->wakeup_on_mpv_render_update;
    if(SDL_PushEvent(&event) < 0) {
        MPV_ERR("SDL_PushEvent (render_update) failed: %s", SDL_GetError());
    } else {
        MPV_LOG("Render update event pushed");
    }
}

static bool set_option_string_checked(mpv_handle *mpv, const char *name, const char *value) {
    MPV_LOG("Setting option: %s = %s", name, value);
    int err = mpv_set_option_string(mpv, name, value);
    if(err < 0) {
        MPV_ERR("mpv_set_option_string(%s=%s) failed: %s", name, value, mpv_error_string(err));
        return false;
    }
    MPV_LOG("Option %s set successfully", name);
    return true;
}

static bool set_property_string_checked(mpv_handle *mpv, const char *name, const char *value) {
    MPV_LOG("Setting property: %s = %s", name, value);
    int err = mpv_set_property_string(mpv, name, value);
    if(err < 0) {
        MPV_ERR("mpv_set_property_string(%s=%s) failed: %s", name, value, mpv_error_string(err));
        return false;
    }
    MPV_LOG("Property %s set successfully", name);
    return true;
}

Mpv::~Mpv() {
    MPV_LOG("Mpv destructor called");
    destroy();
}

bool Mpv::create(bool use_system_mpv_config, const char *profile) {
    MPV_LOG("=== MPV CREATE START ===");
    MPV_LOG("use_system_mpv_config=%d, profile=%s", use_system_mpv_config, profile ? profile : "(null)");

    if(created) {
        MPV_LOG("Already created, returning false");
        return false;
    }

    MPV_LOG("Calling mpv_create()...");
    mpv = mpv_create();
    if(!mpv) {
        MPV_ERR("mpv_create failed");
        return false;
    }
    MPV_LOG("mpv_create() successful, handle=%p", (void*)mpv);

    if(use_system_mpv_config) {
        MPV_LOG("Using system mpv config");
        if(!set_option_string_checked(mpv, "config", "yes")) {
            mpv_destroy(mpv);
            mpv = nullptr;
            return false;
        }
        if(!set_option_string_checked(mpv, "load-scripts", "yes")) {
            mpv_destroy(mpv);
            mpv = nullptr;
            return false;
        }
    }

    if(!set_option_string_checked(mpv, "hwdec", "auto")) {
        mpv_destroy(mpv);
        mpv = nullptr;
        return false;
    }
    if(profile && profile[0] != '\0') {
        MPV_LOG("Applying profile: %s", profile);
        if(!set_option_string_checked(mpv, "profile", profile)) {
            mpv_destroy(mpv);
            mpv = nullptr;
            return false;
        }
    }
    if(!set_option_string_checked(mpv, "gpu-api", "opengl")) {
        mpv_destroy(mpv);
        mpv = nullptr;
        return false;
    }
    // Set after "profile" so profile defaults can't override it.
    if(!set_option_string_checked(mpv, "vo", "libmpv")) {
        mpv_destroy(mpv);
        mpv = nullptr;
        return false;
    }

    MPV_LOG("Calling mpv_initialize()...");
    if(mpv_initialize(mpv) < 0) {
        MPV_ERR("mpv_initialize failed");
        mpv_destroy(mpv);
        mpv = nullptr;
        return false;
    }
    MPV_LOG("mpv_initialize() successful");

    if(!set_property_string_checked(mpv, "options/vo", "libmpv")) {
        mpv_destroy(mpv);
        mpv = nullptr;
        return false;
    }
    if(!set_property_string_checked(mpv, "options/gpu-api", "opengl")) {
        mpv_destroy(mpv);
        mpv = nullptr;
        return false;
    }

    MPV_LOG("Requesting log messages at '%s' level", g_mpv_debug ? "info" : "warn");
    if(mpv_request_log_messages(mpv, g_mpv_debug ? "info" : "warn") < 0) {
        MPV_ERR("mpv_request_log_messages failed");
    }

    MPV_LOG("Setting up OpenGL render context...");
    mpv_opengl_init_params gl_init_params;
    memset(&gl_init_params, 0, sizeof(gl_init_params));
    gl_init_params.get_proc_address = get_proc_address_mpv;

    int advanced_control = 0;

    mpv_render_param params[] = {
        { MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL },
        { MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init_params },
        { MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced_control },
        //{ MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, 0 }, // TODO: Manually sync after this
        { MPV_RENDER_PARAM_INVALID, 0 }
    };

    MPV_LOG("Calling mpv_render_context_create()...");
    int render_err = mpv_render_context_create(&mpv_gl, mpv, params);
    if(render_err < 0) {
        MPV_ERR("mpv_render_context_create failed: %s", mpv_error_string(render_err));
        MPV_LOG("Retrying without MPV_RENDER_PARAM_ADVANCED_CONTROL...");
        mpv_render_param fallback_params[] = {
            { MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL },
            { MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init_params },
            { MPV_RENDER_PARAM_INVALID, 0 }
        };
        mpv_gl = nullptr;
        render_err = mpv_render_context_create(&mpv_gl, mpv, fallback_params);
        if(render_err < 0) {
            MPV_ERR("mpv_render_context_create (fallback) failed: %s", mpv_error_string(render_err));
            mpv_destroy(mpv);
            mpv = nullptr;
            mpv_gl = nullptr;
            return false;
        }
    }
    MPV_LOG("mpv_render_context_create() successful, context=%p", (void*)mpv_gl);

    MPV_LOG("Registering SDL events...");
    wakeup_on_mpv_render_update = SDL_RegisterEvents(1);
    wakeup_on_mpv_events = SDL_RegisterEvents(1);
    if(wakeup_on_mpv_render_update == (uint32_t)-1 || wakeup_on_mpv_events == (uint32_t)-1) {
        MPV_ERR("SDL_RegisterEvents failed");
        // TODO: Remove registered events?
        wakeup_on_mpv_render_update = -1;
        wakeup_on_mpv_events = -1;
        mpv_render_context_free(mpv_gl);
        mpv_destroy(mpv);
        mpv = nullptr;
        mpv_gl = nullptr;
        return false;
    }

    MPV_LOG("Setting up callbacks...");
    mpv_set_wakeup_callback(mpv, on_mpv_events, this);
    mpv_render_context_set_update_callback(mpv_gl, on_mpv_render_update, this);

    created = true;
    MPV_LOG("=== MPV CREATE COMPLETE ===");
    return true;
}

bool Mpv::destroy() {
    MPV_LOG("Mpv::destroy() called");
    if(!created) {
        MPV_LOG("Not created, nothing to destroy");
        return true;
    }

    if(mpv_gl) {
        MPV_LOG("Freeing render context...");
        mpv_render_context_free(mpv_gl);
    }
    if(mpv) {
        MPV_LOG("Destroying mpv handle...");
        mpv_destroy(mpv);
    }

    created = false;
    MPV_LOG("Mpv::destroy() complete");
    return true;
}

bool Mpv::load_file(const char *path) {
    MPV_LOG("load_file() called with path: %s", path);
    if(!created) {
        MPV_ERR("load_file() called but mpv not created");
        return false;
    }

    const char *cmd[] = { "loadfile", path, nullptr };
    MPV_LOG("Calling mpv_command_async(loadfile)...");
    int err = mpv_command_async(mpv, 0, cmd);
    if(err < 0) {
        MPV_ERR("mpv_command_async(loadfile %s) failed: %s", path, mpv_error_string(err));
        return false;
    }
    MPV_LOG("load_file() command sent successfully");
    return true;
}

void Mpv::on_event(SDL_Event &event, bool *render_update, int64_t *width, int64_t *height, bool *quit, int *error) {
    if(render_update)
        *render_update = false;

    if(width)
        *width = 0;

    if(height)
        *height = 0;

    if(quit)
        *quit = false;

    if(error)
        *error = 0;

    if(!created)
        return;

    if(event.type == wakeup_on_mpv_render_update) {
        MPV_LOG("Render update event received");
        if(render_update)
            *render_update = true;
    }

    if(event.type == wakeup_on_mpv_events) {
        while(true) {
            mpv_event *mp_event = mpv_wait_event(mpv, 0);
            if(mp_event->event_id == MPV_EVENT_NONE)
                break;

            // Log all mpv events (except log messages which are already logged)
            if(mp_event->event_id != MPV_EVENT_LOG_MESSAGE) {
                MPV_LOG("MPV event: %s (id=%d)", mpv_event_name(mp_event->event_id), mp_event->event_id);
            }

            if(mp_event->event_id == MPV_EVENT_LOG_MESSAGE) {
                mpv_event_log_message *msg = (mpv_event_log_message*)mp_event->data;
                fprintf(stderr, "mpv[%s] %s", msg->level, msg->text);
            }

            if(mp_event->event_id == MPV_EVENT_END_FILE) {
                mpv_event_end_file *msg = (mpv_event_end_file*)mp_event->data;
                MPV_LOG("MPV_EVENT_END_FILE: reason=%d", msg->reason);
                if(msg->reason == MPV_END_FILE_REASON_ERROR) {
                    MPV_ERR("Video ended with error: %s", mpv_error_string(msg->error));
                    show_notification("vr video player mpv video error", mpv_error_string(msg->error), "critical");
                    if(quit) {
                        *quit = true;
                        *error = -1;
                    }
                }
                if(msg->reason == MPV_END_FILE_REASON_EOF) {
                    MPV_LOG("Video ended (EOF)");
                    show_notification("vr video player", "the video ended", "low");
                    if(quit)
                        *quit = true;
                }
            }

            if(mp_event->event_id == MPV_EVENT_VIDEO_RECONFIG) {
                int64_t new_width = 0;
                mpv_get_property(mpv, "width", MPV_FORMAT_INT64, &new_width);

                int64_t new_height = 0;
                mpv_get_property(mpv, "height", MPV_FORMAT_INT64, &new_height);

                MPV_LOG("MPV_EVENT_VIDEO_RECONFIG: new dimensions %ldx%ld", new_width, new_height);

                if(width)
                    *width = new_width;

                if(height)
                    *height = new_height;
            }
        }
    }
}

void Mpv::seek(double seconds) {
    MPV_LOG("seek() called: %f seconds", seconds);
    if(!created) {
        MPV_ERR("seek() called but mpv not created");
        return;
    }

    char seconds_str[128];
    snprintf(seconds_str, sizeof(seconds_str), "%f", seconds);

    const char *cmd[] = { "seek", seconds_str, nullptr };
    mpv_command_async(mpv, 0, cmd);
    MPV_LOG("seek command sent");
}

void Mpv::toggle_pause() {
    MPV_LOG("toggle_pause() called");
    if(!created) {
        MPV_ERR("toggle_pause() called but mpv not created");
        return;
    }

    paused = !paused;
    int pause_value = paused ? 1 : 0;
    MPV_LOG("Setting pause state to: %d", pause_value);
    mpv_set_property_async(mpv, 0, "pause", MPV_FORMAT_FLAG, &pause_value);
}

void Mpv::draw(unsigned int framebuffer_id, int width, int height) {
    if(!created)
        return;

    mpv_opengl_fbo fbo;
    memset(&fbo, 0, sizeof(fbo));
    fbo.fbo = framebuffer_id;
    fbo.w = width;
    fbo.h = height;

    int flip_y = 0;
    int shit = 1;

    mpv_render_param params[] = {
        { MPV_RENDER_PARAM_OPENGL_FBO, &fbo },
        { MPV_RENDER_PARAM_FLIP_Y, &flip_y },
        //{ MPV_RENDER_PARAM_SKIP_RENDERING, &shit },
        { MPV_RENDER_PARAM_INVALID, 0 }
    };

    int res = mpv_render_context_render(mpv_gl, params);
    if(res < 0)
        MPV_ERR("mpv_render_context_render failed: %s", mpv_error_string(res));
    GLenum gl_err = glGetError();
    if(gl_err != GL_NO_ERROR)
        MPV_ERR("glGetError after mpv_render_context_render: 0x%x", gl_err);
}

uint64_t Mpv::render_update() {
    if(!created || !mpv_gl)
        return 0;

    uint64_t flags = mpv_render_context_update(mpv_gl);
    MPV_LOG("mpv_render_context_update flags=0x%llx (frame=%d)",
        (unsigned long long)flags,
        (flags & MPV_RENDER_UPDATE_FRAME) ? 1 : 0);
    return flags;
}

void Mpv::set_debug(bool enabled) {
    g_mpv_debug = enabled;
}
