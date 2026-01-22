#include "../include/window_texture.h"
#include <X11/extensions/Xcomposite.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>

// Verbose logging macros for window_texture.c
static void wt_get_timestamp(char *buf, size_t buf_size) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm *tm_info = localtime(&tv.tv_sec);
    snprintf(buf, buf_size, "%02d:%02d:%02d.%03ld",
        tm_info->tm_hour, tm_info->tm_min, tm_info->tm_sec, tv.tv_usec / 1000);
}

#define WT_LOG(fmt, ...) do { \
    char _ts[32]; wt_get_timestamp(_ts, sizeof(_ts)); \
    fprintf(stderr, "[%s][WT %s:%d] " fmt "\n", _ts, __FILE__, __LINE__, ##__VA_ARGS__); \
    fflush(stderr); \
} while(0)

#define WT_ERR(fmt, ...) do { \
    char _ts[32]; wt_get_timestamp(_ts, sizeof(_ts)); \
    fprintf(stderr, "[%s][WT ERROR %s:%d] " fmt "\n", _ts, __FILE__, __LINE__, ##__VA_ARGS__); \
    fflush(stderr); \
} while(0)

static int x11_supports_composite_named_window_pixmap(Display *display) {
    int extension_major;
    int extension_minor;
    WT_LOG("Checking XComposite extension...");
    if(!XCompositeQueryExtension(display, &extension_major, &extension_minor)) {
        WT_ERR("XCompositeQueryExtension failed");
        return 0;
    }
    WT_LOG("XComposite extension found (major=%d, minor=%d)", extension_major, extension_minor);

    int major_version;
    int minor_version;
    int result = XCompositeQueryVersion(display, &major_version, &minor_version) && (major_version > 0 || minor_version >= 2);
    WT_LOG("XComposite version: %d.%d, NamedWindowPixmap supported: %d", major_version, minor_version, result);
    return result;
}

int window_texture_init(WindowTexture *window_texture, Display *display, Window window) {
    WT_LOG("window_texture_init() called for window %lu", window);
    window_texture->display = display;
    window_texture->window = window;
    window_texture->pixmap = None;
    window_texture->glx_pixmap = None;
    window_texture->texture_id = 0;
    window_texture->redirected = 0;

    if(!x11_supports_composite_named_window_pixmap(display)) {
        WT_ERR("Composite named window pixmap not supported");
        return 1;
    }

    WT_LOG("Redirecting window for compositing...");
    XCompositeRedirectWindow(display, window, CompositeRedirectAutomatic);
    window_texture->redirected = 1;
    WT_LOG("Window redirected, calling window_texture_on_resize()");
    return window_texture_on_resize(window_texture);
}

static void window_texture_cleanup(WindowTexture *self, int delete_texture) {
    WT_LOG("window_texture_cleanup() called (delete_texture=%d)", delete_texture);
    if(delete_texture && self->texture_id) {
        WT_LOG("Deleting texture %u", self->texture_id);
        glDeleteTextures(1, &self->texture_id);
        self->texture_id = 0;
    }

    if(self->glx_pixmap) {
        WT_LOG("Destroying GLX pixmap");
        glXDestroyPixmap(self->display, self->glx_pixmap);
        glXReleaseTexImageEXT(self->display, self->glx_pixmap, GLX_FRONT_EXT);
        self->glx_pixmap = None;
    }

    if(self->pixmap) {
        WT_LOG("Freeing X pixmap");
        XFreePixmap(self->display, self->pixmap);
        self->pixmap = None;
    }
    WT_LOG("window_texture_cleanup() complete");
}

void window_texture_deinit(WindowTexture *self) {
    WT_LOG("window_texture_deinit() called");
    if(self->redirected) {
        WT_LOG("Unredirecting window");
        XCompositeUnredirectWindow(self->display, self->window, CompositeRedirectAutomatic);
        self->redirected = 0;
    }
    window_texture_cleanup(self, 1);
    WT_LOG("window_texture_deinit() complete");
}

int window_texture_on_resize(WindowTexture *self) {
    WT_LOG("window_texture_on_resize() called for window %lu", self->window);
    window_texture_cleanup(self, 0);

    int result = 0;
    GLXFBConfig *configs = NULL;
    Pixmap pixmap = None;
    GLXPixmap glx_pixmap = None;
    GLuint texture_id = 0;
    int glx_pixmap_bound = 0;

    const int pixmap_config[] = {
        GLX_BIND_TO_TEXTURE_RGB_EXT, True,
        GLX_DRAWABLE_TYPE, GLX_PIXMAP_BIT | GLX_WINDOW_BIT,
        GLX_BIND_TO_TEXTURE_TARGETS_EXT, GLX_TEXTURE_2D_BIT_EXT,
        /*GLX_BIND_TO_MIPMAP_TEXTURE_EXT, True,*/
        GLX_BUFFER_SIZE, 24,
        GLX_RED_SIZE, 8,
        GLX_GREEN_SIZE, 8,
        GLX_BLUE_SIZE, 8,
        GLX_ALPHA_SIZE, 0,
        None
    };

    const int pixmap_attribs[] = {
        GLX_TEXTURE_TARGET_EXT, GLX_TEXTURE_2D_EXT,
        GLX_TEXTURE_FORMAT_EXT, GLX_TEXTURE_FORMAT_RGB_EXT,
        /*GLX_MIPMAP_TEXTURE_EXT, True,*/
        None
    };

    WT_LOG("Getting window attributes...");
    XWindowAttributes attr;
    if (!XGetWindowAttributes(self->display, self->window, &attr)) {
        WT_ERR("Failed to get window attributes");
        return 1;
    }
    WT_LOG("Window attributes: %dx%d, depth=%d", attr.width, attr.height, attr.depth);

    WT_LOG("Choosing FB config...");
    GLXFBConfig config;
    int c;
    configs = glXChooseFBConfig(self->display, 0, pixmap_config, &c);
    if(!configs) {
        WT_ERR("Failed to choose fb config");
        return 1;
    }
    WT_LOG("Got %d FB configs", c);

    int found = 0;
    for (int i = 0; i < c; i++) {
        config = configs[i];
        XVisualInfo *visual = glXGetVisualFromFBConfig(self->display, config);
        if (!visual)
            continue;

        if (attr.depth != visual->depth) {
            XFree(visual);
            continue;
        }
        XFree(visual);
        found = 1;
        WT_LOG("Found matching FB config at index %d", i);
        break;
    }

    if(!found) {
        WT_ERR("No matching fb config found for depth %d", attr.depth);
        result = 1;
        goto cleanup;
    }

    WT_LOG("Creating composite named window pixmap...");
    pixmap = XCompositeNameWindowPixmap(self->display, self->window);
    if(!pixmap) {
        WT_ERR("XCompositeNameWindowPixmap failed");
        result = 2;
        goto cleanup;
    }
    WT_LOG("Created pixmap: %lu", pixmap);

    WT_LOG("Creating GLX pixmap...");
    glx_pixmap = glXCreatePixmap(self->display, config, pixmap, pixmap_attribs);
    if(!glx_pixmap) {
        WT_ERR("glXCreatePixmap failed");
        result = 3;
        goto cleanup;
    }
    WT_LOG("Created GLX pixmap: %lu", glx_pixmap);

    if(self->texture_id == 0) {
        WT_LOG("Generating new texture...");
        glGenTextures(1, &texture_id);
        if(texture_id == 0) {
            WT_ERR("glGenTextures failed");
            result = 4;
            goto cleanup;
        }
        WT_LOG("Generated texture: %u", texture_id);
        glBindTexture(GL_TEXTURE_2D, texture_id);
    } else {
        WT_LOG("Reusing existing texture: %u", self->texture_id);
        glBindTexture(GL_TEXTURE_2D, self->texture_id);
    }

    WT_LOG("Binding texture image...");
    glXBindTexImageEXT(self->display, glx_pixmap, GLX_FRONT_EXT, NULL);
    glx_pixmap_bound = 1;

    glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
    glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
    glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
    glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );

    float fLargest = 0.0f;
    glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &fLargest);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, fLargest);
    WT_LOG("Texture parameters set (anisotropy=%.1f)", fLargest);

    glBindTexture(GL_TEXTURE_2D, 0);

    XFree(configs);
    self->pixmap = pixmap;
    self->glx_pixmap = glx_pixmap;
    if(texture_id != 0)
        self->texture_id = texture_id;
    WT_LOG("window_texture_on_resize() complete, texture_id=%u", self->texture_id);
    return 0;

    cleanup:
    WT_ERR("window_texture_on_resize() failed with result %d", result);
    if(texture_id != 0)     glDeleteTextures(1, &texture_id);
    if(glx_pixmap)          glXDestroyPixmap(self->display, glx_pixmap);
    if(glx_pixmap_bound)    glXReleaseTexImageEXT(self->display, glx_pixmap, GLX_FRONT_EXT);
    if(pixmap)              XFreePixmap(self->display, pixmap);
    if(configs)             XFree(configs);
    return result;
}

GLuint window_texture_get_opengl_texture_id(WindowTexture *self) {
    return self->texture_id;
}
