/* The PC version's mouse and keyboard layer (RECOMP_MKB, Win32 raw input)
 * does not exist on these hosts: the enhanced mode's calls in manual_*.c
 * find no pointer, no key and no binding. */
#include <stddef.h>

int mkb_action(const char *name) { (void)name; return 0; }
int mkb_in_use(void) { return 0; }
int mkb_mouse_look(double *yaw_deg, double *pitch_deg) { (void)yaw_deg; (void)pitch_deg; return 0; }
int mkb_pointer_click(void) { return 0; }
void mkb_pointer_show(void) {}
void mkb_title_aiming(void) {}
const char *mkb_bound_key(const char *name, int n) { (void)name; (void)n; return NULL; }
int xbox_FramebufferWindowPointer(int *x, int *y) { (void)x; (void)y; return 0; }

int nf_key_bound(const char *name, const char *key) { (void)name; (void)key; return 0; }
const char *nf_prompt_key(const char *name, int menu, const char *arrow)
{ (void)name; (void)menu; (void)arrow; return NULL; }
size_t nf_key_label(const char *k1, const char *k2, char *out, size_t cap)
{ (void)k1; (void)k2; (void)out; (void)cap; return 0; }
void nf_backend_menu_box(int on, int x0, int y0, int x1, int y1)
{ (void)on; (void)x0; (void)y0; (void)x1; (void)y1; }

/* Until the GL back end lands: the CPU rasteriser. */
void nightfire_gpu_backend_register(void) {}
