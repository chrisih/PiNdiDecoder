#pragma once
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <xf86drmMode.h>

static uint32_t find_overlay(int fd, uint32_t format, unsigned index, uint32_t requested) {
    drmModePlaneRes *planes=drmModeGetPlaneResources(fd);
    if (!planes) return 0;
    uint32_t result=0;
    for (uint32_t i=0; i<planes->count_planes && !result; ++i) {
        if (requested && requested!=planes->planes[i]) continue;
        drmModePlane *plane=drmModeGetPlane(fd,planes->planes[i]);
        if (!plane) continue;
        if (plane->possible_crtcs & (1u<<index)) {
            for (uint32_t j=0; j<plane->count_formats; ++j) {
                if (plane->formats[j]==format) {
                    result=plane->plane_id;
                    break;
                }
            }
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(planes);
    return result;
}

static int find_output(int fd, uint32_t format, uint32_t *crtc, uint32_t *plane, int *top) {
    drmModeRes *resources=drmModeGetResources(fd);
    if (!resources) return -1;
    int result=-1;
    for (int i=0; i<resources->count_connectors && result<0; ++i) {
        drmModeConnector *conn=drmModeGetConnectorCurrent(fd,resources->connectors[i]);
        if (!conn) continue;
        drmModeEncoder *encoder=NULL;
        if (conn->connector_type==DRM_MODE_CONNECTOR_HDMIA &&
            conn->connection==DRM_MODE_CONNECTED && conn->encoder_id)
            encoder=drmModeGetEncoder(fd,conn->encoder_id);
        drmModeFreeConnector(conn);
        if (!encoder) continue;
        uint32_t id=encoder->crtc_id;
        drmModeFreeEncoder(encoder);
        if (!id || (*crtc && *crtc!=id)) continue;

        int index=0;
        while (index<resources->count_crtcs && resources->crtcs[index]!=id) ++index;
        if (index==resources->count_crtcs || index>=32) continue;
        drmModeCrtc *mode=drmModeGetCrtc(fd,id);
        if (!mode) continue;
        if (mode->mode_valid && !(mode->mode.flags & DRM_MODE_FLAG_INTERLACE) &&
            mode->width==1920 && (mode->height==1080 || mode->height==1200)) {
            uint32_t overlay=find_overlay(fd,format,(unsigned)index,*plane);
            if (overlay) {
                *top=(mode->height-1080)/2;
                *crtc=id;
                *plane=overlay;
                result=0;
            }
        }
        drmModeFreeCrtc(mode);
    }
    drmModeFreeResources(resources);
    return result;
}

// Pi 4 can expose V3D on card0 and the HDMI controller on card1.
// Keep the active mode and center the 1080-line overlay without scaling.
static int open_hdmi_output(uint32_t format, uint32_t *crtc, uint32_t *plane, int *top) {
    if ((!*crtc) != (!*plane)) return -1;
    for (unsigned card=0; card<8; ++card) {
        char path[32];
        snprintf(path,sizeof(path),"/dev/dri/card%u",card);
        int fd=open(path,O_RDWR|O_CLOEXEC);
        if (fd<0) continue;
        if (find_output(fd,format,crtc,plane,top)==0) {
            fprintf(stderr,"KMS %s crtc=%u plane=%u overlay y=%d\n",path,*crtc,*plane,*top);
            return fd;
        }
        close(fd);
    }
    return -1;
}
