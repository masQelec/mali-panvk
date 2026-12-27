/*
 * Experimental KodiELEC FBDEV Vulkan WSI.
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <dlfcn.h>
#include <time.h>
#include "util/cnd_monotonic.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>

#include "vk_instance.h"
#include "vk_util.h"
#include "wsi_common_entrypoints.h"
#include "wsi_common_private.h"
#include "wsi_fbdev_egl.h"


/* VK17F_SHARED_PRESENTER */

enum fbdev_image_state {
   FBDEV_AVAILABLE = 0,
   FBDEV_ACQUIRED,
   FBDEV_PRESENTING,
};

struct wsi_fbdev_swapchain;

struct wsi_fbdev_presenter {
   struct fbdev_context egl;

   struct {
      struct wsi_fbdev_swapchain *chain;
      uint32_t index;
   } async_present, fifo[2];

   unsigned fifo_head;
   unsigned fifo_count;
   bool fifo_running;

   /* VK24: permanent EGL worker. */
   thrd_t worker;
   mtx_t worker_lock;
   cnd_t worker_cond;

   bool worker_stop;
   bool worker_result;

   bool (*worker_fn)(struct wsi_fbdev_presenter *, void *);
   void *worker_arg;

   uint64_t present_sum_ns;
   uint64_t present_max_ns;
   unsigned present_samples;

   mtx_t state_lock;
   mtx_t egl_lock;
   struct u_cnd_monotonic available;

   bool lost;

   int owner_fd;
   unsigned refs;

   VkDevice device;
   VkIcdSurfaceBase *surface;

   struct wsi_fbdev_swapchain *active;
};

struct wsi_fbdev_image {
   struct wsi_image base;
   struct fbdev_image egl;

   enum fbdev_image_state state;
};

struct wsi_fbdev_swapchain {
   struct wsi_swapchain base;

   struct wsi_fbdev_presenter *presenter;

   bool base_initialized;
   bool retired;

   uint32_t next_image;
   uint32_t initialized_images;

   struct wsi_fbdev_image images[];
};

/*
 * One physical FBDEV output per process.
 *
 * Lock order:
 * registry -> EGL -> state.
 */
static once_flag fbdev_registry_once = ONCE_FLAG_INIT;
static mtx_t fbdev_registry_lock;
static bool fbdev_registry_ready;

static struct wsi_fbdev_presenter *fbdev_presenter;

static void
wsi_fbdev_registry_init(void)
{
   fbdev_registry_ready =
      mtx_init(&fbdev_registry_lock, mtx_plain)
         == thrd_success;
}

static void
wsi_fbdev_mark_lost(struct wsi_fbdev_presenter *p)
{
   mtx_lock(&p->state_lock);
   p->lost = true;
   u_cnd_monotonic_broadcast(&p->available);
   mtx_unlock(&p->state_lock);
}

static bool
wsi_fbdev_is_lost(struct wsi_fbdev_presenter *p)
{
   mtx_lock(&p->state_lock);
   bool lost = p->lost;
   mtx_unlock(&p->state_lock);
   return lost;
}


/* VK24: all EGL/GLES operations execute on this thread. */

static bool
fbdev_async_present(
   struct wsi_fbdev_presenter *p, void *arg);

static int
fbdev_worker_main(void *arg)
{
   struct wsi_fbdev_presenter *p = arg;

   mtx_lock(&p->worker_lock);

   for (;;) {
      while (!p->worker_fn &&
             !p->fifo_count &&
             !p->worker_stop) {
         if (cnd_wait(&p->worker_cond, &p->worker_lock)
             != thrd_success)
            abort();
      }

      if (p->worker_stop)
         break;

      if (p->fifo_count) {
         p->async_present = p->fifo[p->fifo_head];
         p->fifo_head = (p->fifo_head + 1) % 2;
         p->fifo_count--;
         p->fifo_running = true;

         cnd_broadcast(&p->worker_cond);
         mtx_unlock(&p->worker_lock);

         fbdev_async_present(p, NULL);

         mtx_lock(&p->worker_lock);
         p->fifo_running = false;
         cnd_broadcast(&p->worker_cond);
         continue;
      }

      bool (*fn)(struct wsi_fbdev_presenter *, void *) =
         p->worker_fn;
      void *data = p->worker_arg;

      mtx_unlock(&p->worker_lock);
      bool result = fn(p, data);
      mtx_lock(&p->worker_lock);

      p->worker_result = result;
      p->worker_fn = NULL;
      p->worker_arg = NULL;

      cnd_broadcast(&p->worker_cond);
   }

   mtx_unlock(&p->worker_lock);
   return 0;
}

static bool
fbdev_worker_start(struct wsi_fbdev_presenter *p)
{
   if (mtx_init(&p->worker_lock, mtx_plain)
       != thrd_success)
      return false;

   if (cnd_init(&p->worker_cond) != thrd_success) {
      mtx_destroy(&p->worker_lock);
      return false;
   }

   if (thrd_create(&p->worker, fbdev_worker_main, p)
       != thrd_success) {
      cnd_destroy(&p->worker_cond);
      mtx_destroy(&p->worker_lock);
      return false;
   }

   puts("VK24_EGL_WORKER=STARTED");
   puts("VK27_ASYNC_MODE=ENABLED");
   fprintf(stderr, "VK27C_FIFO=ENABLED capacity=2\n");
   return true;
}

/* Caller holds egl_lock for the complete request. */
static bool
fbdev_worker_call(
   struct wsi_fbdev_presenter *p,
   bool (*fn)(struct wsi_fbdev_presenter *, void *),
   void *arg)
{
   mtx_lock(&p->worker_lock);

   while (p->worker_fn ||
          p->fifo_count ||
          p->fifo_running) {
      if (cnd_wait(&p->worker_cond, &p->worker_lock)
          != thrd_success)
         abort();
   }

   if (p->worker_stop)
      abort();

   p->worker_fn = fn;
   p->worker_arg = arg;

   cnd_broadcast(&p->worker_cond);

   while (p->worker_fn) {
      if (cnd_wait(&p->worker_cond, &p->worker_lock)
          != thrd_success)
         abort();
   }

   bool result = p->worker_result;

   mtx_unlock(&p->worker_lock);
   return result;
}

static void
fbdev_worker_shutdown(struct wsi_fbdev_presenter *p)
{
   mtx_lock(&p->worker_lock);

   if (p->worker_fn ||
       p->fifo_count ||
       p->fifo_running)
      abort();

   p->worker_stop = true;
   cnd_broadcast(&p->worker_cond);

   mtx_unlock(&p->worker_lock);

   if (thrd_join(p->worker, NULL) != thrd_success)
      abort();

   cnd_destroy(&p->worker_cond);
   mtx_destroy(&p->worker_lock);

   puts("VK24_EGL_WORKER=STOPPED");
}

static bool
fbdev_worker_import(
   struct wsi_fbdev_presenter *p,
   void *arg)
{
   struct wsi_fbdev_swapchain *chain = arg;

   if (!p->egl.ready) {
      const char *path =
         getenv("KODIELEC_FBDEV_MALI_LIBRARY");

      if (!path || path[0] != '/' ||
          !persistent_init(&p->egl, path, 1920, 1080))
         return false;

      puts("VK24_EGL_CONTEXT=PERMANENT");
   }

   for (uint32_t i = 0;
        i < chain->initialized_images; i++) {
      struct wsi_image *image = &chain->images[i].base;

      if (!fbdev_import_image(
             &p->egl,
             &chain->images[i].egl,
             image->dma_buf_fd,
             image->offsets[0],
             image->row_pitches[0]))
         return false;
   }

   return true;
}

static bool
fbdev_worker_present(
   struct wsi_fbdev_presenter *p,
   void *arg)
{
   struct fbdev_image *image = arg;

   if (!p->egl.ready || !image->texture)
      return false;

   p->egl.ps = image->texture;

   /* glFinish and eglSwapBuffers remain unchanged. */
   return persistent_frame(&p->egl, 0, 0);
}

static bool
fbdev_worker_destroy(
   struct wsi_fbdev_presenter *p,
   void *arg)
{
   struct wsi_fbdev_swapchain *chain = arg;
   bool has_images = false;

   for (uint32_t i = 0;
        i < chain->initialized_images; i++) {
      if (chain->images[i].egl.texture ||
          chain->images[i].egl.image != EGL_NO_IMAGE_KHR)
         has_images = true;
   }

   bool ok = true;

   if (has_images) {
      if (!p->egl.ready)
         return false;

      p->egl.p_glFinish();

      for (uint32_t i = 0;
           i < chain->initialized_images; i++) {
         if (!fbdev_release_image(
                &p->egl, &chain->images[i].egl))
            ok = false;
      }
   }

   if (ok && p->refs == 1)
      ok = persistent_close(&p->egl);

   return ok;
}

static uint64_t
fbdev_worker_now_ns(void)
{
   struct timespec ts;

   if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
      return 0;

   return (uint64_t)ts.tv_sec * 1000000000ull +
          (uint64_t)ts.tv_nsec;
}

static void
fbdev_worker_measure(
   struct wsi_fbdev_presenter *p,
   uint64_t start)
{
   uint64_t end = fbdev_worker_now_ns();

   if (!start || !end || end < start)
      return;

   uint64_t elapsed = end - start;

   p->present_sum_ns += elapsed;

   if (elapsed > p->present_max_ns)
      p->present_max_ns = elapsed;

   if (++p->present_samples == 120) {
      fprintf(stderr,
         "VK24_PRESENT_TOTAL mean_ms=%.3f max_ms=%.3f n=120\n",
         p->present_sum_ns / 120.0 / 1000000.0,
         p->present_max_ns / 1000000.0);

      p->present_sum_ns = 0;
      p->present_max_ns = 0;
      p->present_samples = 0;
   }
}

static struct wsi_fbdev_presenter *
wsi_fbdev_presenter_create(
   VkDevice device,
   VkIcdSurfaceBase *surface,
   VkResult *result)
{
   struct wsi_fbdev_presenter *p =
      calloc(1, sizeof(*p));

   if (!p) {
      *result = VK_ERROR_OUT_OF_HOST_MEMORY;
      return NULL;
   }

   p->owner_fd = -1;
   p->device = device;
   p->surface = surface;

   *result = VK_ERROR_INITIALIZATION_FAILED;

   if (mtx_init(&p->state_lock, mtx_plain) != thrd_success)
      goto fail_free;

   if (mtx_init(&p->egl_lock, mtx_plain) != thrd_success)
      goto fail_state;

   if (u_cnd_monotonic_init(&p->available) != thrd_success)
      goto fail_egl;

   p->owner_fd = open(
      "/run/masqelec-vulkan-fbdev.lock",
      O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW,
      0600);

   if (p->owner_fd < 0)
      goto fail_cond;

   if (flock(p->owner_fd, LOCK_EX | LOCK_NB) < 0) {
      *result = VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
      goto fail_fd;
   }

   if (!fbdev_worker_start(p))
      goto fail_fd;

   puts("FBDEV_SHARED_PRESENTER=CREATED");

   *result = VK_SUCCESS;
   return p;

fail_fd:
   close(p->owner_fd);
fail_cond:
   u_cnd_monotonic_destroy(&p->available);
fail_egl:
   mtx_destroy(&p->egl_lock);
fail_state:
   mtx_destroy(&p->state_lock);
fail_free:
   free(p);
   return NULL;
}

static struct wsi_image *
wsi_fbdev_get_image(
   struct wsi_swapchain *base,
   uint32_t index)
{
   struct wsi_fbdev_swapchain *chain =
      (struct wsi_fbdev_swapchain *)base;

   return &chain->images[index].base;
}

static VkResult
wsi_fbdev_release_images(
   struct wsi_swapchain *base,
   uint32_t count,
   const uint32_t *indices)
{
   struct wsi_fbdev_swapchain *chain =
      (struct wsi_fbdev_swapchain *)base;

   struct wsi_fbdev_presenter *p = chain->presenter;

   mtx_lock(&p->state_lock);

   if (p->lost) {
      mtx_unlock(&p->state_lock);
      return VK_ERROR_SURFACE_LOST_KHR;
   }

   for (uint32_t i = 0; i < count; i++) {
      if (indices[i] >= base->image_count ||
          chain->images[indices[i]].state != FBDEV_ACQUIRED) {
         mtx_unlock(&p->state_lock);
         return VK_ERROR_INITIALIZATION_FAILED;
      }
   }

   for (uint32_t i = 0; i < count; i++)
      chain->images[indices[i]].state = FBDEV_AVAILABLE;

   u_cnd_monotonic_broadcast(&p->available);
   mtx_unlock(&p->state_lock);

   return VK_SUCCESS;
}


/* VK27A: one outstanding asynchronous presentation. */

static bool
fbdev_async_present(
   struct wsi_fbdev_presenter *p, void *arg)
{
   (void)arg;

   struct wsi_fbdev_swapchain *chain =
      p->async_present.chain;

   uint32_t index = p->async_present.index;

   uint64_t start = fbdev_worker_now_ns();

   bool ok = false;

   if (!wsi_fbdev_is_lost(p))
      ok = fbdev_worker_present(
         p, &chain->images[index].egl);

   fbdev_worker_measure(p, start);

   mtx_lock(&p->state_lock);

   if (ok) {
      chain->images[index].state = FBDEV_AVAILABLE;
   } else {
      p->lost = true;
      fprintf(stderr, "VK27_ASYNC_PRESENT=FAILED\n");
   }

   u_cnd_monotonic_broadcast(&p->available);

   mtx_unlock(&p->state_lock);

   return ok;
}

/* Caller holds egl_lock. Worker never takes egl_lock. */

static bool
fbdev_async_submit(
   struct wsi_fbdev_presenter *p,
   struct wsi_fbdev_swapchain *chain,
   uint32_t index)
{
   mtx_lock(&p->worker_lock);

   uint64_t start = fbdev_worker_now_ns();

   while (p->worker_fn ||
          p->fifo_count == 2) {
      if (cnd_wait(&p->worker_cond, &p->worker_lock)
          != thrd_success)
         abort();
   }

   uint64_t end = fbdev_worker_now_ns();

   static _Thread_local uint64_t sum;
   static _Thread_local uint64_t peak;
   static _Thread_local unsigned count;

   if (start && end >= start) {
      uint64_t ns = end - start;

      sum += ns;

      if (ns > peak)
         peak = ns;

      if (++count == 120) {
         fprintf(stderr,
            "VK27_QUEUE_WAIT mean_ms=%.3f max_ms=%.3f n=120\n",
            sum / 120000000.0,
            peak / 1000000.0);

         sum = peak = 0;
         count = 0;
      }
   }

   if (p->worker_stop || wsi_fbdev_is_lost(p)) {
      mtx_unlock(&p->worker_lock);
      return false;
   }

   unsigned tail =
      (p->fifo_head + p->fifo_count) % 2;

   p->fifo[tail].chain = chain;
   p->fifo[tail].index = index;
   p->fifo_count++;

   static _Thread_local unsigned depth_sum;
   static _Thread_local unsigned depth_peak;
   static _Thread_local unsigned depth_count;

   unsigned depth =
      p->fifo_count + (p->fifo_running ? 1 : 0);

   depth_sum += depth;

   if (depth > depth_peak)
      depth_peak = depth;

   if (++depth_count == 120) {
      fprintf(stderr,
         "VK27C_FIFO mean_depth=%.3f peak=%u n=120\n",
         depth_sum / 120.0, depth_peak);

      depth_sum = depth_peak = depth_count = 0;
   }

   cnd_broadcast(&p->worker_cond);

   mtx_unlock(&p->worker_lock);

   return true;
}

static VkResult
wsi_fbdev_queue_present(
   struct wsi_swapchain *base,
   uint32_t index,
   uint64_t present_id,
   const VkPresentRegionKHR *damage)
{
   struct wsi_fbdev_swapchain *chain =
      (struct wsi_fbdev_swapchain *)base;

   struct wsi_fbdev_presenter *p = chain->presenter;

   (void)present_id;
   (void)damage;

   mtx_lock(&p->egl_lock);
   mtx_lock(&p->state_lock);

   if (p->lost ||
       index >= base->image_count ||
       chain->images[index].state != FBDEV_ACQUIRED) {
      mtx_unlock(&p->state_lock);
      mtx_unlock(&p->egl_lock);
      return VK_ERROR_SURFACE_LOST_KHR;
   }

   /*
    * Retired swapchains may still present
    * images acquired before retirement.
    */
   chain->images[index].state = FBDEV_PRESENTING;

   mtx_unlock(&p->state_lock);

   bool ok = fbdev_async_submit(
      p, chain, index);

   if (!ok)
      wsi_fbdev_mark_lost(p);

   mtx_unlock(&p->egl_lock);

   return ok ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR;
}

static VkResult
wsi_fbdev_acquire_next_image(
   struct wsi_swapchain *base,
   const VkAcquireNextImageInfoKHR *info,
   uint32_t *index)
{
   struct wsi_fbdev_swapchain *chain =
      (struct wsi_fbdev_swapchain *)base;

   struct wsi_fbdev_presenter *p = chain->presenter;

   struct timespec deadline = {0};

   if (info->timeout != 0 &&
       info->timeout != UINT64_MAX) {
      if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0)
         return VK_ERROR_INITIALIZATION_FAILED;

      deadline.tv_sec += info->timeout / 1000000000ull;
      deadline.tv_nsec += info->timeout % 1000000000ull;

      if (deadline.tv_nsec >= 1000000000L) {
         deadline.tv_sec++;
         deadline.tv_nsec -= 1000000000L;
      }
   }

   bool expired = false;

   mtx_lock(&p->state_lock);

   for (;;) {
      if (p->lost) {
         mtx_unlock(&p->state_lock);
         return VK_ERROR_SURFACE_LOST_KHR;
      }

      if (chain->retired) {
         mtx_unlock(&p->state_lock);
         return VK_ERROR_OUT_OF_DATE_KHR;
      }

      for (uint32_t i = 0; i < base->image_count; i++) {
         uint32_t n =
            (chain->next_image + i) % base->image_count;

         if (chain->images[n].state == FBDEV_AVAILABLE) {
            chain->images[n].state = FBDEV_ACQUIRED;
            chain->next_image = (n + 1) % base->image_count;
            *index = n;

            mtx_unlock(&p->state_lock);
            return VK_SUCCESS;
         }
      }

      if (info->timeout == 0) {
         mtx_unlock(&p->state_lock);
         return VK_NOT_READY;
      }

      if (expired) {
         mtx_unlock(&p->state_lock);
         return VK_TIMEOUT;
      }

      int ret;

      if (info->timeout == UINT64_MAX) {
         ret = u_cnd_monotonic_wait(
            &p->available, &p->state_lock);
      } else {
         ret = u_cnd_monotonic_timedwait(
            &p->available, &p->state_lock, &deadline);
      }

      if (ret == thrd_timedout) {
         expired = true;
         continue;
      }

      if (ret != thrd_success) {
         mtx_unlock(&p->state_lock);
         return VK_ERROR_INITIALIZATION_FAILED;
      }
   }
}

static VkResult
wsi_fbdev_destroy(
   struct wsi_swapchain *base,
   const VkAllocationCallbacks *allocator)
{
   struct wsi_fbdev_swapchain *chain =
      (struct wsi_fbdev_swapchain *)base;

   struct wsi_fbdev_presenter *p = chain->presenter;

   mtx_lock(&fbdev_registry_lock);
   mtx_lock(&p->egl_lock);

   if (p->active == chain)
      p->active = NULL;

   bool ok = fbdev_worker_call(
      p, fbdev_worker_destroy, chain);

   if (!ok) {
      /*
       * Preserve all potentially referenced Vulkan
       * images and the native window until process exit.
       */
      wsi_fbdev_mark_lost(p);

      fprintf(stderr,
         "FBDEV_SHARED_CLEANUP=FAILED; "
         "framebuffer ownership retained\n");

      mtx_unlock(&p->egl_lock);
      mtx_unlock(&fbdev_registry_lock);
      return VK_ERROR_SURFACE_LOST_KHR;
   }

   mtx_unlock(&p->egl_lock);

   for (uint32_t i = 0; i < chain->initialized_images; i++)
      wsi_destroy_image(base, &chain->images[i].base);

   if (chain->base_initialized)
      wsi_swapchain_finish(base);

   p->refs--;

   if (!p->refs) {
      fbdev_worker_shutdown(p);
      fbdev_presenter = NULL;

      close(p->owner_fd);
      u_cnd_monotonic_destroy(&p->available);

      mtx_destroy(&p->egl_lock);
      mtx_destroy(&p->state_lock);

      free(p);

      puts("FBDEV_SHARED_PRESENTER=DESTROYED");
   }

   vk_free(allocator, chain);

   mtx_unlock(&fbdev_registry_lock);

   return VK_SUCCESS;
}

static VkResult
wsi_fbdev_create_swapchain(
   VkIcdSurfaceBase *surface,
   VkDevice device,
   struct wsi_device *wsi,
   const VkSwapchainCreateInfoKHR *info,
   const VkAllocationCallbacks *allocator,
   struct wsi_swapchain **out)
{
   *out = NULL;

   call_once(&fbdev_registry_once, wsi_fbdev_registry_init);

   if (!fbdev_registry_ready)
      return VK_ERROR_INITIALIZATION_FAILED;

   mtx_lock(&fbdev_registry_lock);

   VkResult result = VK_ERROR_INITIALIZATION_FAILED;

   struct wsi_fbdev_presenter *p = fbdev_presenter;

   if (info->oldSwapchain != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(wsi_swapchain, old_base, info->oldSwapchain);

      if (!old_base ||
          old_base->destroy != wsi_fbdev_destroy ||
          old_base->device != device)
         goto fail_unlock;

      struct wsi_fbdev_swapchain *old =
         (struct wsi_fbdev_swapchain *)old_base;

      if (!p || old->presenter != p ||
          p->surface != surface ||
          p->active != old)
         goto fail_unlock;

      /*
       * Retirement occurs before subsequent allocations
       * and remains effective if replacement fails.
       */
      mtx_lock(&p->state_lock);

      old->retired = true;
      p->active = NULL;

      u_cnd_monotonic_broadcast(&p->available);

      mtx_unlock(&p->state_lock);

      puts("FBDEV_OLD_SWAPCHAIN=RETIRED");
   }

   if (info->minImageCount < 2 ||
       info->minImageCount > FBDEV_MAX_IMAGES ||
       info->imageArrayLayers != 1 ||
       info->imageUsage == 0 ||
       (info->imageUsage &
        ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
          VK_IMAGE_USAGE_TRANSFER_DST_BIT |
          VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
          VK_IMAGE_USAGE_SAMPLED_BIT)) != 0 ||
       info->imageFormat != VK_FORMAT_R8G8B8A8_UNORM ||
       info->imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR ||
       info->presentMode != VK_PRESENT_MODE_FIFO_KHR ||
       info->imageExtent.width != 1920 ||
       info->imageExtent.height != 1080 ||
       info->preTransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
       info->compositeAlpha != VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ||
       info->flags != 0)
      goto fail_unlock;

   if (p) {
      if (p->device != device ||
          p->surface != surface ||
          p->active) {
         result = VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
         goto fail_unlock;
      }

      if (wsi_fbdev_is_lost(p)) {
         result = VK_ERROR_SURFACE_LOST_KHR;
         goto fail_unlock;
      }
   }

   uint32_t count = info->minImageCount;

   size_t size =
      sizeof(struct wsi_fbdev_swapchain) +
      count * sizeof(struct wsi_fbdev_image);

   struct wsi_fbdev_swapchain *chain =
      vk_zalloc(allocator, size, 8,
                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   if (!chain) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail_unlock;
   }

   if (!p) {
      p = wsi_fbdev_presenter_create(
         device, surface, &result);

      if (!p) {
         vk_free(allocator, chain);
         goto fail_unlock;
      }

      fbdev_presenter = p;
   } else {
      puts("FBDEV_SHARED_PRESENTER=REUSED");
   }

   p->refs++;
   p->active = chain;
   chain->presenter = p;

   struct wsi_base_image_params params = {
      .image_type = WSI_IMAGE_TYPE_FBDEV,
   };

   result = wsi_swapchain_init(
      wsi, &chain->base, device,
      info, &params, allocator);

   if (result != VK_SUCCESS)
      goto fail_destroy;

   chain->base_initialized = true;

   chain->base.destroy = wsi_fbdev_destroy;
   chain->base.get_wsi_image = wsi_fbdev_get_image;

   chain->base.acquire_next_image =
      wsi_fbdev_acquire_next_image;

   chain->base.release_images =
      wsi_fbdev_release_images;

   chain->base.queue_present =
      wsi_fbdev_queue_present;

   chain->base.present_mode =
      VK_PRESENT_MODE_FIFO_KHR;

   chain->base.image_count = count;

   for (uint32_t i = 0; i < count; i++) {
      result = wsi_create_image(
         &chain->base,
         &chain->base.image_info,
         &chain->images[i].base);

      if (result != VK_SUCCESS)
         goto fail_destroy;

      chain->initialized_images++;
      chain->images[i].state = FBDEV_AVAILABLE;
   }

   result = VK_ERROR_INITIALIZATION_FAILED;

   mtx_lock(&p->egl_lock);

   if (wsi_fbdev_is_lost(p)) {
      result = VK_ERROR_SURFACE_LOST_KHR;
      mtx_unlock(&p->egl_lock);
      goto fail_destroy;
   }

   bool imported = fbdev_worker_call(
      p, fbdev_worker_import, chain);

   if (!imported)
      wsi_fbdev_mark_lost(p);

   mtx_unlock(&p->egl_lock);

   if (!imported)
      goto fail_destroy;

   *out = &chain->base;

   mtx_unlock(&fbdev_registry_lock);

   return VK_SUCCESS;

fail_destroy:
   mtx_unlock(&fbdev_registry_lock);

   wsi_fbdev_destroy(&chain->base, allocator);

   return result;

fail_unlock:
   mtx_unlock(&fbdev_registry_lock);
   return result;
}

/* VK14_FBDEV_SURFACE */

static VkResult
wsi_fbdev_get_support(
   VkIcdSurfaceBase *surface,
   struct wsi_device *wsi,
   uint32_t family,
   VkBool32 *supported)
{
   *supported = family == 0;
   return VK_SUCCESS;
}

static VkResult
wsi_fbdev_get_capabilities2(
   VkIcdSurfaceBase *surface,
   struct wsi_device *wsi,
   const void *info_next,
   VkSurfaceCapabilities2KHR *caps)
{
   caps->surfaceCapabilities =
      (VkSurfaceCapabilitiesKHR) {
         .minImageCount = 2,
         .maxImageCount = FBDEV_MAX_IMAGES,
         .currentExtent = {1920, 1080},
         .minImageExtent = {1920, 1080},
         .maxImageExtent = {1920, 1080},
         .maxImageArrayLayers = 1,
         .supportedTransforms =
            VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
         .currentTransform =
            VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
         .supportedCompositeAlpha =
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
         .supportedUsageFlags =
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
          VK_IMAGE_USAGE_TRANSFER_DST_BIT |
          VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
          VK_IMAGE_USAGE_SAMPLED_BIT,
      };

   return VK_SUCCESS;
}

static VkResult
wsi_fbdev_get_formats(
   VkIcdSurfaceBase *surface,
   struct wsi_device *wsi,
   uint32_t *count,
   VkSurfaceFormatKHR *formats)
{
   if (!formats) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (*count == 0)
      return VK_INCOMPLETE;

   formats[0] = (VkSurfaceFormatKHR) {
      .format = VK_FORMAT_R8G8B8A8_UNORM,
      .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
   };

   *count = 1;
   return VK_SUCCESS;
}

static VkResult
wsi_fbdev_get_formats2(
   VkIcdSurfaceBase *surface,
   struct wsi_device *wsi,
   const void *info_next,
   uint32_t *count,
   VkSurfaceFormat2KHR *formats)
{
   if (!formats) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (*count == 0)
      return VK_INCOMPLETE;

   formats[0].surfaceFormat =
      (VkSurfaceFormatKHR) {
         .format = VK_FORMAT_R8G8B8A8_UNORM,
         .colorSpace =
            VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      };

   *count = 1;
   return VK_SUCCESS;
}

static VkResult
wsi_fbdev_get_present_modes(
   VkIcdSurfaceBase *surface,
   struct wsi_device *wsi,
   uint32_t *count,
   VkPresentModeKHR *modes)
{
   if (!modes) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (*count == 0)
      return VK_INCOMPLETE;

   modes[0] = VK_PRESENT_MODE_FIFO_KHR;

   *count = 1;
   return VK_SUCCESS;
}

static VkResult
wsi_fbdev_get_present_rectangles(
   VkIcdSurfaceBase *surface,
   struct wsi_device *wsi,
   uint32_t *count,
   VkRect2D *rects)
{
   if (!rects) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (*count == 0)
      return VK_INCOMPLETE;

   rects[0] = (VkRect2D) {
      .offset = {0, 0},
      .extent = {1920, 1080},
   };

   *count = 1;
   return VK_SUCCESS;
}

VkResult
wsi_fbdev_init_wsi(
   struct wsi_device *wsi,
   const VkAllocationCallbacks *alloc)
{
   struct wsi_interface *iface =
      vk_zalloc(alloc, sizeof(*iface), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);

   if (!iface)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   iface->get_support =
      wsi_fbdev_get_support;

   iface->get_capabilities2 =
      wsi_fbdev_get_capabilities2;

   iface->get_formats =
      wsi_fbdev_get_formats;

   iface->get_formats2 =
      wsi_fbdev_get_formats2;

   iface->get_present_modes =
      wsi_fbdev_get_present_modes;

   iface->get_present_rectangles =
      wsi_fbdev_get_present_rectangles;

   iface->create_swapchain =
      wsi_fbdev_create_swapchain;

   wsi->wsi[VK_ICD_WSI_PLATFORM_DISPLAY] = iface;

   return VK_SUCCESS;
}

void
wsi_fbdev_finish_wsi(
   struct wsi_device *wsi,
   const VkAllocationCallbacks *alloc)
{
   vk_free(
      alloc,
      wsi->wsi[VK_ICD_WSI_PLATFORM_DISPLAY]);

   wsi->wsi[VK_ICD_WSI_PLATFORM_DISPLAY] = NULL;
}


/* VK14_FBDEV_DISPLAY_API */

#define FBDEV_DISPLAY ((VkDisplayKHR)(uintptr_t)1)
#define FBDEV_MODE ((VkDisplayModeKHR)(uintptr_t)2)

static const VkDisplayModeParametersKHR fbdev_mode = {
   .visibleRegion = {1920, 1080},
   .refreshRate = 60000,
};

VKAPI_ATTR VkResult VKAPI_CALL
wsi_GetPhysicalDeviceDisplayPropertiesKHR(
   VkPhysicalDevice physicalDevice,
   uint32_t *count,
   VkDisplayPropertiesKHR *properties)
{
   if (!properties) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (!*count)
      return VK_INCOMPLETE;

   properties[0] = (VkDisplayPropertiesKHR) {
      .display = FBDEV_DISPLAY,
      .displayName = "KodiELEC FBDEV HDMI",
      .physicalDimensions = {0, 0},
      .physicalResolution = {1920, 1080},
      .supportedTransforms =
         VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .planeReorderPossible = VK_FALSE,
      .persistentContent = VK_FALSE,
   };

   *count = 1;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_GetPhysicalDeviceDisplayPlanePropertiesKHR(
   VkPhysicalDevice physicalDevice,
   uint32_t *count,
   VkDisplayPlanePropertiesKHR *properties)
{
   if (!properties) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (!*count)
      return VK_INCOMPLETE;

   properties[0] = (VkDisplayPlanePropertiesKHR) {
      .currentDisplay = FBDEV_DISPLAY,
      .currentStackIndex = 0,
   };

   *count = 1;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_GetDisplayPlaneSupportedDisplaysKHR(
   VkPhysicalDevice physicalDevice,
   uint32_t planeIndex,
   uint32_t *count,
   VkDisplayKHR *displays)
{
   if (planeIndex != 0)
      return VK_ERROR_INITIALIZATION_FAILED;

   if (!displays) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (!*count)
      return VK_INCOMPLETE;

   displays[0] = FBDEV_DISPLAY;

   *count = 1;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_GetDisplayModePropertiesKHR(
   VkPhysicalDevice physicalDevice,
   VkDisplayKHR display,
   uint32_t *count,
   VkDisplayModePropertiesKHR *properties)
{
   if (display != FBDEV_DISPLAY)
      return VK_ERROR_INITIALIZATION_FAILED;

   if (!properties) {
      *count = 1;
      return VK_SUCCESS;
   }

   if (!*count)
      return VK_INCOMPLETE;

   properties[0] = (VkDisplayModePropertiesKHR) {
      .displayMode = FBDEV_MODE,
      .parameters = fbdev_mode,
   };

   *count = 1;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_CreateDisplayModeKHR(
   VkPhysicalDevice physicalDevice,
   VkDisplayKHR display,
   const VkDisplayModeCreateInfoKHR *info,
   const VkAllocationCallbacks *allocator,
   VkDisplayModeKHR *mode)
{
   if (display != FBDEV_DISPLAY ||
       info->flags != 0 ||
       info->parameters.visibleRegion.width != 1920 ||
       info->parameters.visibleRegion.height != 1080 ||
       info->parameters.refreshRate != 60000)
      return VK_ERROR_INITIALIZATION_FAILED;

   *mode = FBDEV_MODE;

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_GetDisplayPlaneCapabilitiesKHR(
   VkPhysicalDevice physicalDevice,
   VkDisplayModeKHR mode,
   uint32_t planeIndex,
   VkDisplayPlaneCapabilitiesKHR *caps)
{
   if (mode != FBDEV_MODE || planeIndex != 0)
      return VK_ERROR_INITIALIZATION_FAILED;

   *caps = (VkDisplayPlaneCapabilitiesKHR) {
      .supportedAlpha =
         VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
      .minSrcPosition = {0, 0},
      .maxSrcPosition = {0, 0},
      .minSrcExtent = {1920, 1080},
      .maxSrcExtent = {1920, 1080},
      .minDstPosition = {0, 0},
      .maxDstPosition = {0, 0},
      .minDstExtent = {1920, 1080},
      .maxDstExtent = {1920, 1080},
   };

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_CreateDisplayPlaneSurfaceKHR(
   VkInstance _instance,
   const VkDisplaySurfaceCreateInfoKHR *info,
   const VkAllocationCallbacks *allocator,
   VkSurfaceKHR *out)
{
   VK_FROM_HANDLE(vk_instance, instance, _instance);

   *out = VK_NULL_HANDLE;

   if (info->flags != 0 ||
       info->displayMode != FBDEV_MODE ||
       info->planeIndex != 0 ||
       info->planeStackIndex != 0 ||
       info->transform !=
          VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
       info->alphaMode !=
          VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR ||
       info->imageExtent.width != 1920 ||
       info->imageExtent.height != 1080)
      return VK_ERROR_INITIALIZATION_FAILED;

   VkIcdSurfaceDisplay *surface =
      vk_zalloc2(&instance->alloc, allocator,
                 sizeof(*surface), 8,
                 VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   if (!surface)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   surface->base.platform =
      VK_ICD_WSI_PLATFORM_DISPLAY;

   surface->displayMode = info->displayMode;
   surface->planeIndex = info->planeIndex;
   surface->planeStackIndex = info->planeStackIndex;
   surface->transform = info->transform;
   surface->globalAlpha = info->globalAlpha;
   surface->alphaMode = info->alphaMode;
   surface->imageExtent = info->imageExtent;

   *out = VkIcdSurfaceBase_to_handle(&surface->base);

   return VK_SUCCESS;
}
