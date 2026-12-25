/* Exports a PipeWire device that does nothing, until it reads a line.
   pipelost.sh uses it as a device that can be unplugged. */
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <pipewire/pipewire.h>
#include <pipewire/impl.h>
#include <spa/monitor/device.h>
#include <spa/monitor/utils.h>
#include <spa/param/param.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>
struct impl { struct spa_device device; struct spa_hook_list hooks; struct pw_main_loop *loop; };
static const struct spa_dict_item items[] = {
  { PW_KEY_DEVICE_NAME, "fake.device" }, { PW_KEY_DEVICE_NICK, "Fake" }, { PW_KEY_DEVICE_DESCRIPTION, "Fake" },
  { PW_KEY_MEDIA_CLASS, "Audio/Device" }, { PW_KEY_DEVICE_API, "fake" } };
static int add_listener(void *o, struct spa_hook *l, const struct spa_device_events *e, void *d) {
  struct impl *i = o; struct spa_hook_list save;
  spa_hook_list_isolate(&i->hooks, &save, l, e, d);
  struct spa_param_info params[1] = { SPA_PARAM_INFO(SPA_PARAM_EnumRoute, SPA_PARAM_INFO_READ) };
  struct spa_dict dict = SPA_DICT_INIT_ARRAY(items);
  struct spa_device_info info = SPA_DEVICE_INFO_INIT();
  info.change_mask = SPA_DEVICE_CHANGE_MASK_PROPS | SPA_DEVICE_CHANGE_MASK_PARAMS;
  info.props = &dict; info.params = params; info.n_params = 1;
  spa_device_emit_info(&i->hooks, &info);
  spa_hook_list_join(&i->hooks, &save);
  return 0;
}
static int dsync(void *o, int seq) { struct impl *i = o; spa_device_emit_result(&i->hooks, seq, 0, 0, NULL); return 0; }
static int enum_params(void *o, int seq, uint32_t id, uint32_t start, uint32_t num, const struct spa_pod *filter) {
  struct impl *i = o; uint8_t b[1024]; struct spa_pod_builder pb = SPA_POD_BUILDER_INIT(b, sizeof(b));
  if (id != SPA_PARAM_EnumRoute) return -ENOENT;
  if (start > 0) return 0;
  struct spa_result_device_params r = { 0 };
  r.id = id; r.index = 0; r.next = 1;
  r.param = spa_pod_builder_add_object(&pb, SPA_TYPE_OBJECT_ParamRoute, id,
    SPA_PARAM_ROUTE_index, SPA_POD_Int(0), SPA_PARAM_ROUTE_direction, SPA_POD_Id(SPA_DIRECTION_OUTPUT),
    SPA_PARAM_ROUTE_name, SPA_POD_String("out"), SPA_PARAM_ROUTE_available, SPA_POD_Id(SPA_PARAM_AVAILABILITY_yes));
  spa_device_emit_result(&i->hooks, seq, 0, SPA_RESULT_TYPE_DEVICE_PARAMS, &r);
  return 0;
}
static const struct spa_device_methods methods = { SPA_VERSION_DEVICE_METHODS, .add_listener = add_listener, .sync = dsync, .enum_params = enum_params };
static void bound(void *d, uint32_t id) { printf("%u\n", id); fflush(stdout); }
static const struct pw_proxy_events pe = { PW_VERSION_PROXY_EVENTS, .bound = bound };
static void on_stdin(void *d, int fd, uint32_t mask) { struct impl *i = d; pw_main_loop_quit(i->loop); }
int main(int c, char **v) {
  struct impl i = { 0 }; struct spa_hook h = { 0 };
  pw_init(&c, &v);
  i.loop = pw_main_loop_new(NULL);
  struct pw_context *ctx = pw_context_new(pw_main_loop_get_loop(i.loop), NULL, 0);
  pw_context_load_module(ctx, "libpipewire-module-client-device", NULL, NULL);
  struct pw_core *core = pw_context_connect(ctx, NULL, 0);
  if (!core) { perror("connect"); return 1; }
  spa_hook_list_init(&i.hooks);
  i.device.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Device, SPA_VERSION_DEVICE, &methods, &i);
  struct spa_dict dict = SPA_DICT_INIT_ARRAY(items);
  struct pw_proxy *p = pw_core_export(core, SPA_TYPE_INTERFACE_Device, &dict, &i.device, 0);
  if (!p) { perror("export"); return 1; }
  pw_proxy_add_listener(p, &h, &pe, NULL);
  pw_loop_add_io(pw_main_loop_get_loop(i.loop), 0, SPA_IO_IN | SPA_IO_HUP, false, on_stdin, &i);
  pw_main_loop_run(i.loop);
  return 0;
}
