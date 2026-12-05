#ifndef DM_FG_CAPTURE_H
#define DM_FG_CAPTURE_H

typedef struct {
    int slot;
    VkBuffer buf;
    uint32_t w, h, dkind;
    VkBuffer ab;
    vkimg_t *color;
    uint32_t fdraws, over;   // the final pass's draws; passes drawn into the window texture after it (a menu drawn over the picture: fg.h fg_menu)
} fg_cap_t;

int vk_fg_take(vkimg_t *win, fg_cap_t *capture);
int vk_fg_snapshot_color(VkCommandBuffer cb, const vkimg_t *src, vkimg_t *dst);

#endif
