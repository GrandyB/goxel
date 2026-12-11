/* Goxel 3D voxels editor
 *
 * copyright (c) 2024-present Guillaume Chereau <guillaume@noctua-software.com>
 *
 * Goxel is free software: you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * Goxel is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * goxel.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "goxel.h"

#include <stdlib.h>
#include <string.h>

/*
 * Coat uppermost solids with a stack of snow voxels.
 * Heights come from the active subtree, all visible layers, or one
 * reference layer (plus descendants). Snow is written to a new layer
 * or added onto the current layer.
 */

enum {
    SNOW_OUTPUT_NEW = 0,
    SNOW_OUTPUT_CURRENT = 1,
};

typedef struct {
    filter_t filter;
    int depth;
    uint8_t color[4];
    bool include_empty;
    int output; /* SNOW_OUTPUT_* */
    bool current_layer_only;
    /* 0 = all visible layers. Stored as id: undo replaces layer pointers. */
    int height_layer_id;
} filter_snow_t;

static const uint8_t k_default_color[4] = {255, 250, 250, 255};

static void reset_defaults(filter_snow_t *filter)
{
    filter->depth = 1;
    memcpy(filter->color, k_default_color, 4);
    filter->include_empty = false;
    filter->output = SNOW_OUTPUT_NEW;
    filter->current_layer_only = false;
    filter->height_layer_id = 0;
}

static volume_t *merge_subtree(const image_t *img, const layer_t *root)
{
    volume_t *merged;
    layer_t *layer;

    if (!img || !root)
        return NULL;
    merged = volume_new();
    if (!merged)
        return NULL;
    image_update((image_t *)img);
    DL_FOREACH(img->layers, layer) {
        if (!layer_is_ancestor(img, root, layer))
            continue;
        if (!layer->volume)
            continue;
        volume_merge(merged, layer->volume, MODE_OVER, NULL);
    }
    return merged;
}

static bool resolve_scan_region(const volume_t *heights, int start[3],
                                int dims[3], int *floor_z)
{
    float box[4][4];
    int bbox[2][3];

    if (!goxel.image)
        return false;

    if (!box_is_null(goxel.image->box)) {
        mat4_copy(goxel.image->box, box);
        box_get_start_pos(box, start);
        box_get_dimensions(box, dims);
        *floor_z = start[2];
        return dims[0] > 0 && dims[1] > 0;
    }

    if (!heights || !volume_get_bbox(heights, bbox, true))
        return false;
    if (bbox[0][0] > bbox[1][0] || bbox[0][1] > bbox[1][1])
        return false;

    start[0] = bbox[0][0];
    start[1] = bbox[0][1];
    start[2] = bbox[0][2];
    dims[0] = bbox[1][0] - bbox[0][0] + 1;
    dims[1] = bbox[1][1] - bbox[0][1] + 1;
    dims[2] = bbox[1][2] - bbox[0][2] + 1;
    *floor_z = bbox[0][2];
    return dims[0] > 0 && dims[1] > 0;
}

static void generate_snow(filter_snow_t *filter)
{
    const volume_t *height_vol = NULL;
    volume_t *owned = NULL;
    layer_t *ref;
    layer_t *dest;
    int start[3], dims[3];
    int floor_z = 0;
    int bbox[2][3];
    int z_lo = 0, z_hi = -1;
    int x, y, z, i, idx;
    int depth;
    int *tops = NULL;
    uint8_t *occupied = NULL;
    uint8_t voxel[4];
    volume_iterator_t src_it;
    volume_iterator_t dst_it;
    int pos[3];
    int cells;

    if (!goxel.image)
        return;

    if (filter->current_layer_only) {
        if (!goxel.image->active_layer)
            return;
        owned = merge_subtree(goxel.image, goxel.image->active_layer);
        height_vol = owned;
    } else if (filter->height_layer_id > 0) {
        ref = layer_find(goxel.image, filter->height_layer_id);
        if (!ref) {
            filter->height_layer_id = 0;
            height_vol = goxel_get_layers_volume(goxel.image);
        } else {
            owned = merge_subtree(goxel.image, ref);
            height_vol = owned;
        }
    } else {
        height_vol = goxel_get_layers_volume(goxel.image);
    }

    if (!height_vol)
        goto done;

    if (!resolve_scan_region(height_vol, start, dims, &floor_z))
        goto done;

    if (volume_get_bbox(height_vol, bbox, true) &&
        bbox[0][2] <= bbox[1][2]) {
        z_lo = bbox[0][2];
        z_hi = bbox[1][2];
    }

    cells = dims[0] * dims[1];
    tops = malloc((size_t)cells * sizeof(int));
    occupied = calloc((size_t)cells, 1);
    if (!tops || !occupied)
        goto done;

    src_it = volume_get_accessor(height_vol);
    for (y = 0; y < dims[1]; y++) {
        for (x = 0; x < dims[0]; x++) {
            idx = y * dims[0] + x;
            tops[idx] = 0;
            pos[0] = start[0] + x;
            pos[1] = start[1] + y;
            if (z_hi < z_lo)
                continue;
            for (z = z_hi; z >= z_lo; z--) {
                pos[2] = z;
                if (volume_get_alpha_at(height_vol, &src_it, pos) != 0) {
                    tops[idx] = z;
                    occupied[idx] = 1;
                    break;
                }
            }
        }
    }

    if (filter->output == SNOW_OUTPUT_CURRENT) {
        dest = goxel.image->active_layer;
        if (!dest || !image_layer_can_edit(goxel.image, dest))
            goto done;
    }

    image_history_push(goxel.image);

    if (filter->output == SNOW_OUTPUT_CURRENT) {
        dest = goxel.image->active_layer;
        if (!dest || !dest->volume ||
            !image_layer_can_edit(goxel.image, dest))
            goto done;
    } else {
        dest = image_ensure_layer_for_generation(
            goxel.image, "Snow", LAYER_TARGET_NEW_LAYER);
        if (!dest || !dest->volume)
            goto done;
    }

    depth = filter->depth;
    if (depth < 1)
        depth = 1;
    memcpy(voxel, filter->color, 4);
    if (voxel[3] == 0)
        voxel[3] = 255;

    dst_it = volume_get_accessor(dest->volume);
    for (y = 0; y < dims[1]; y++) {
        for (x = 0; x < dims[0]; x++) {
            int snow_z;

            idx = y * dims[0] + x;
            if (occupied[idx])
                snow_z = tops[idx] + 1;
            else if (filter->include_empty)
                snow_z = floor_z;
            else
                continue;

            pos[0] = start[0] + x;
            pos[1] = start[1] + y;
            for (i = 0; i < depth; i++) {
                pos[2] = snow_z + i;
                volume_set_at(dest->volume, &dst_it, pos, voxel);
            }
        }
    }

done:
    free(tops);
    free(occupied);
    if (owned)
        volume_delete(owned);
}

static int gui(filter_t *filter_)
{
    filter_snow_t *filter = (void *)filter_;
    bool has_layer;
    bool can_generate;
    layer_t *height_layer;
    const char *preview;
    const char *help_text =
        "Coat the map with snow on the uppermost block of each column. "
        "Depth stacks that many blocks above the surface. Heights come "
        "from all visible layers, one reference layer, or the current "
        "layer only.";

    goxel_set_help_text(help_text);
    gui_label_size_push(80);

    if (gui_collapsing_header("Hint", false))
        gui_text_wrapped(help_text);

    gui_input_int("Depth", &filter->depth, 1, 256);
    if (filter->depth < 1)
        filter->depth = 1;
    gui_color_small("Color", filter->color);
    gui_checkbox("Include empty columns", &filter->include_empty,
                 "When on, empty columns also receive snow starting at the "
                 "scan floor. When off, only columns with a block are coated.");

    has_layer = goxel.image && goxel.image->active_layer;
    if (!has_layer && filter->output != SNOW_OUTPUT_NEW)
        filter->output = SNOW_OUTPUT_NEW;

    gui_text("Output");
    gui_row_begin(2);
    gui_selectable_toggle("New layer", &filter->output, SNOW_OUTPUT_NEW,
                          "Create a new top-level layer for the snow.",
                          -1);
    gui_enabled_begin(has_layer);
    gui_selectable_toggle("Current layer", &filter->output,
                          SNOW_OUTPUT_CURRENT,
                          "Add snow onto the selected layer.",
                          -1);
    gui_alert_if_disabled_clicked(has_layer, "No layer selected",
                                  "Select a layer first.");
    gui_enabled_end();
    gui_row_end();

    if (gui_section_begin("Heights", GUI_SECTION_COLLAPSABLE)) {
        gui_checkbox("Current layer only", &filter->current_layer_only,
                     "When on, heights come from the selected layer and its "
                     "children. When off, use all visible layers or a "
                     "reference layer.");
        if (!filter->current_layer_only) {
            height_layer = NULL;
            if (filter->height_layer_id > 0 && goxel.image) {
                height_layer = layer_find(goxel.image, filter->height_layer_id);
                if (!height_layer)
                    filter->height_layer_id = 0;
            }
            preview = height_layer ? height_layer->name : "All layers";
            gui_text("Reference layer");
            gui_same_line();
            if (gui_combo_begin("##snow_height_layer", preview)) {
                layer_t *cur;
                if (gui_combo_item("All layers", filter->height_layer_id == 0))
                    filter->height_layer_id = 0;
                if (goxel.image) {
                    DL_FOREACH_REVERSE(goxel.image->layers, cur) {
                        if (gui_combo_item(cur->name, cur == height_layer))
                            filter->height_layer_id = cur->id;
                    }
                }
                gui_combo_end();
            }
            gui_tooltip_if_hovered(
                "Layer used for uppermost-block heights. All layers uses "
                "every visible layer.");
        }
    }
    gui_section_end();

    gui_separator();
    if (gui_button("Reset to defaults", -1, 0))
        reset_defaults(filter);

    can_generate = goxel.image != NULL;
    if (filter->current_layer_only && !has_layer)
        can_generate = false;
    if (filter->output == SNOW_OUTPUT_CURRENT) {
        if (!has_layer)
            can_generate = false;
        else if (!image_layer_can_edit(goxel.image,
                                       goxel.image->active_layer))
            can_generate = false;
    }

    gui_enabled_begin(can_generate);
    if (gui_button_primary("Generate", -1, 0))
        generate_snow(filter);
    gui_enabled_end();
    if (!can_generate) {
        if (filter->current_layer_only && !has_layer)
            gui_alert_if_disabled_clicked(false, "No layer selected",
                                          "Select a layer first.");
        else if (filter->output == SNOW_OUTPUT_CURRENT && !has_layer)
            gui_alert_if_disabled_clicked(false, "No layer selected",
                                          "Select a layer first.");
        else if (filter->output == SNOW_OUTPUT_CURRENT && has_layer)
            gui_alert_if_disabled_clicked(false, "Cannot edit layer",
                                          "The selected layer cannot be edited.");
    }

    gui_label_size_pop();
    return 0;
}

static void on_open(filter_t *filter_)
{
    filter_snow_t *filter = (void *)filter_;
    reset_defaults(filter);
}

FILTER_REGISTER(snow, filter_snow_t,
                .name = "Snow",
                .menu = "effects",
                .submenu = "generate",
                .on_open = on_open,
                .panel_width = 320,
                .gui_fn = gui, )
