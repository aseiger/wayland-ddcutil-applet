#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
static void dump(int fd, const char *tag, uint32_t id, uint32_t type){
    drmModeObjectProperties *p = drmModeObjectGetProperties(fd, id, type);
    if(!p){ printf("%s: no props\n", tag); return; }
    printf("%s: %u props ->", tag, p->count_props);
    for(uint32_t j=0;j<p->count_props;j++){
        drmModePropertyRes *pr = drmModeGetProperty(fd, p->props[j]);
        printf(" %s(%llu)", pr?pr->name:"?", (unsigned long long)p->prop_values[j]);
        if(pr) drmModeFreeProperty(pr);
    }
    printf("\n");
    drmModeFreeObjectProperties(p);
}
int main(int argc,char**argv){
    const char *dev = argc>1?argv[1]:"/dev/dri/card1";
    int fd = open(dev, O_RDWR|O_CLOEXEC);
    if(fd<0){perror("open");return 1;}
    printf("== %s ==\n", dev);
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmModeRes *res = drmModeGetResources(fd);
    for(int i=0;i<res->count_crtcs;i++){ char t[32]; snprintf(t,sizeof t,"crtc %u",res->crtcs[i]); dump(fd,t,res->crtcs[i],DRM_MODE_OBJECT_CRTC); }
    for(int i=0;i<res->count_connectors;i++){ char t[32]; snprintf(t,sizeof t,"conn %u",res->connectors[i]); dump(fd,t,res->connectors[i],DRM_MODE_OBJECT_CONNECTOR); }
    drmModePlaneRes *rp = drmModeGetPlaneResources(fd);
    if(rp) for(int i=0;i<rp->count_planes;i++){ char t[32]; snprintf(t,sizeof t,"plane %u",rp->planes[i]); dump(fd,t,rp->planes[i],DRM_MODE_OBJECT_PLANE); }
    close(fd); return 0;
}
