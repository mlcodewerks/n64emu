/* Standalone frontend for the core's LLE ROM tests. */
#include "libretro.h"
#include "../../src/core/runtime.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef CONFORMANCE_DK64_VINES
#include "../../rdp_timing/tests/dk64_vines.h"
#endif
#if defined(_WIN32)
#include <windows.h>
#elif !defined(CONFORMANCE_STATIC_CORE)
#include <dlfcn.h>
#endif

#define CORE_FUNCTIONS(X) X(init) X(deinit) X(set_environment) X(set_video_refresh) \
 X(set_audio_sample) X(set_audio_sample_batch) X(set_input_poll) X(set_input_state) \
 X(load_game) X(unload_game) X(run) X(reset) X(get_memory_data) X(get_memory_size) \
 X(serialize_size) X(serialize) X(unserialize) X(set_controller_port_device) X(get_system_av_info)
struct core_api {
#define DECLARE(name) __typeof__(retro_##name) *name;
 CORE_FUNCTIONS(DECLARE)
#undef DECLARE
};
static struct core_api core;
static unsigned frames, pixel_format, frame_limit;
static int done;
static const char *timing_mode = "on";
static const char *cpu_clock = "1x";
static const char *stop_marker;
static unsigned stop_marker_count=1,stop_markers_seen;
static unsigned char *capture;
static unsigned capture_width, capture_height;
enum { SCAN_WIDTH = 96, SCAN_HEIGHT = 72 };
static unsigned char scanout[SCAN_WIDTH * SCAN_HEIGHT];
static FILE *scan_file, *audio_file, *timing_file;
static uint64_t audio_frames;
static bool capture_failed;
static bool capture_scan;
static double vi_rate;
static void (*av_timing)(struct core_av_timing_snapshot *);
static struct input_interval {
 unsigned first, end, buttons;
 int x, y;
} *inputs;
static size_t input_count, input_index;

static void logger(enum retro_log_level level, const char *fmt, ...) {
 char text[4096]; va_list ap; va_start(ap, fmt); vsnprintf(text, sizeof(text), fmt, ap); va_end(ap);
 fprintf(stderr,"[core %u] %s",(unsigned)level,text);fflush(stderr);
 if(stop_marker && strstr(text,stop_marker) && ++stop_markers_seen>=stop_marker_count)done=1;
 if(strstr(text,"Done!") || strstr(text,"Finished in "))done=1;
 if(strstr(text,"Exception storm detected") || strstr(text,"PANIC"))done=2;
}
static bool environment(unsigned command, void *data) {
 switch(command) {
 case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: ((struct retro_log_callback*)data)->log=logger;return true;
 case RETRO_ENVIRONMENT_GET_VARIABLE: {
  struct retro_variable *v=data;const char *key=v->key;
  if(!strcmp(key,"n64emu_cycle_timing"))v->value=timing_mode;
  else if(!strcmp(key,"n64emu_cpu_overclock"))v->value=cpu_clock;
  else if(capture_scan && !strcmp(key,"wtfn64_renderer"))v->value="softrdp";
  else if(capture_scan && !strcmp(key,"n64emu_rdp_scale"))v->value="1x";
  else if(capture_scan && !strcmp(key,"wtfn64_angrylion_upscale"))v->value="1";
  else {v->value=NULL;return false;}return true;
 }
 case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: *(bool*)data=false;return true;
 case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION: *(unsigned*)data=0;return true;
 case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
 case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
 case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY: *(const char**)data=".";return true;
 case RETRO_ENVIRONMENT_GET_CAN_DUPE: *(bool*)data=true;return true;
 case RETRO_ENVIRONMENT_GET_LANGUAGE: *(unsigned*)data=RETRO_LANGUAGE_ENGLISH;return true;
 case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS: return true;
 case RETRO_ENVIRONMENT_GET_FASTFORWARDING: *(bool*)data=true;return true;
 case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE: *(unsigned*)data=3;return true;
 case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: pixel_format=*(unsigned*)data;return true;
 case RETRO_ENVIRONMENT_SET_VARIABLES:
 case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
 case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
 case RETRO_ENVIRONMENT_SET_GEOMETRY:
 case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: {
  if (capture_scan) {
   const struct retro_system_av_info *av = data;
   vi_rate = av->timing.fps;
   fprintf(stderr, "AV_RATE %u %.9f %.9f\n", frames, vi_rate, av->timing.sample_rate);
  }
  return true;
 }
 case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME: return true;
 case RETRO_ENVIRONMENT_SHUTDOWN: done=1;return true;
 default: return false;
 }
}
static void capture_video(const void *data,unsigned width,unsigned height,size_t pitch) {
 if(!data || data==RETRO_HW_FRAME_BUFFER_VALID || !width || !height)return;
 if(width!=capture_width || height!=capture_height) {
  free(capture);capture=malloc((size_t)width*height*3);capture_width=width;capture_height=height;
 }
 if(!capture)abort();
 for(unsigned y=0;y<height;y++)for(unsigned x=0;x<width;x++) {
  unsigned r,g,b;
  if(pixel_format==RETRO_PIXEL_FORMAT_XRGB8888) {
   uint32_t value;memcpy(&value,(const unsigned char*)data+y*pitch+x*4,4);r=value>>16;g=value>>8;b=value;
  } else {
   uint16_t value;memcpy(&value,(const unsigned char*)data+y*pitch+x*2,2);
   if(pixel_format==RETRO_PIXEL_FORMAT_RGB565){r=((value>>11)&31)*255/31;g=((value>>5)&63)*255/63;b=(value&31)*255/31;}
   else {r=((value>>10)&31)*255/31;g=((value>>5)&31)*255/31;b=(value&31)*255/31;}
  }
  size_t i=((size_t)y*width+x)*3;capture[i]=r;capture[i+1]=g;capture[i+2]=b;
 }
}
static void video(const void *data,unsigned width,unsigned height,size_t pitch) {
 if (!frames || frames + 1 == frame_limit || done) capture_video(data,width,height,pitch);
 if (!scan_file || !data || data == RETRO_HW_FRAME_BUFFER_VALID || !width || !height) return;
 for (unsigned y = 0; y < SCAN_HEIGHT; ++y) {
  const uint8_t *row = (const uint8_t *)data + (y * height / SCAN_HEIGHT) * pitch;
  for (unsigned x = 0; x < SCAN_WIDTH; ++x) {
   const unsigned source = x * width / SCAN_WIDTH;
   unsigned red, green, blue;
   if (pixel_format == RETRO_PIXEL_FORMAT_XRGB8888) {
    uint32_t color;
    memcpy(&color, row + source * 4, 4);
    red = (color >> 16) & 255;
    green = (color >> 8) & 255;
    blue = color & 255;
   } else {
    uint16_t color;
    memcpy(&color, row + source * 2, 2);
    const bool rgb565 = pixel_format == RETRO_PIXEL_FORMAT_RGB565;
    red = ((color >> (rgb565 ? 11 : 10)) & 31) * 255 / 31;
    green = ((color >> 5) & (rgb565 ? 63 : 31)) * 255 / (rgb565 ? 63 : 31);
    blue = (color & 31) * 255 / 31;
   }
   scanout[y * SCAN_WIDTH + x] = (red * 77 + green * 150 + blue * 29) / 256;
  }
 }
}
static size_t audio_batch(const int16_t *data, size_t count)
{
 if (audio_file && fwrite(data, 2 * sizeof(*data), count, audio_file) != count)
  capture_failed = true;
 audio_frames += count;
 return count;
}
static void audio(int16_t left,int16_t right)
{
 const int16_t sample[2] = {left, right};
 audio_batch(sample, 1);
}
static void poll(void){}
static int16_t input(unsigned port,unsigned device,unsigned index,unsigned id)
{
 if (port) return 0;
 while (input_index < input_count && frames >= inputs[input_index].end) ++input_index;
 if (input_index == input_count || frames < inputs[input_index].first) return 0;
 const struct input_interval *current = &inputs[input_index];
 if (device == RETRO_DEVICE_JOYPAD) {
  if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)current->buttons;
  if (id < 16) return (current->buttons >> id) & 1;
 }
 if (device == RETRO_DEVICE_ANALOG && index == RETRO_DEVICE_INDEX_ANALOG_LEFT) {
  if (id == RETRO_DEVICE_ID_ANALOG_X) return current->x;
  if (id == RETRO_DEVICE_ID_ANALOG_Y) return current->y;
 }
 return 0;
}

static bool read_inputs(const char *path)
{
 FILE *file = fopen(path, "r");
 if (!file) return false;
 size_t capacity = 0;
 char line[160];
 while (fgets(line, sizeof(line), file)) {
  struct input_interval next;
  char extra;
  if (sscanf(line, "%u,%u,%u,%d,%d %c", &next.first, &next.end, &next.buttons,
      &next.x, &next.y, &extra) != 5 || next.first >= next.end ||
      (input_count && next.first < inputs[input_count - 1].end) ||
      next.buttons > UINT16_MAX || next.x < INT16_MIN || next.x > INT16_MAX ||
      next.y < INT16_MIN || next.y > INT16_MAX) {
   fclose(file);
   return false;
  }
  if (input_count == capacity) {
   capacity = capacity ? capacity * 2 : 32;
   struct input_interval *grown = realloc(inputs, capacity * sizeof(*inputs));
   if (!grown) { fclose(file); return false; }
   inputs = grown;
  }
  inputs[input_count++] = next;
 }
 const bool ok = !ferror(file);
 return fclose(file) == 0 && ok;
}
int main(int argc,char **argv) {
 stop_marker=getenv("N64EMU_CONFORMANCE_STOP_MARKER");
 const char *marker_count=getenv("N64EMU_CONFORMANCE_STOP_COUNT");
 if(marker_count)stop_marker_count=strtoul(marker_count,NULL,10);
 if(!stop_marker_count){fputs("STOP_COUNT must be positive\n",stderr);return 2;}
#ifdef _WIN32
 SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
 int first=1;
 if(argc>first && !strcmp(argv[first],"--timing-off")){timing_mode="off";++first;}
 if(argc>first && !strncmp(argv[first],"--clock=",8)){
  cpu_clock=argv[first++]+8;
  if(strcmp(cpu_clock,"1x") && strcmp(cpu_clock,"2x") && strcmp(cpu_clock,"4x"))return 2;
 }
 const bool capture_av = argc > first && !strcmp(argv[first], "--capture-av");
 capture_scan = capture_av || (argc > first && !strcmp(argv[first], "--capture-video"));
 if (capture_scan) ++first;
 const bool single_controller = argc > first && !strcmp(argv[first], "--single-controller");
 if (single_controller) ++first;
 if (argc > first && !strcmp(argv[first], "--input")) {
  ++first;
  if (argc <= first || !read_inputs(argv[first++])) {
   fputs("Expected sorted, non-overlapping input rows: start,end,mask,x,y\n", stderr);
   free(inputs);
   return 2;
  }
 }
#ifdef CONFORMANCE_DK64_VINES
 const char *eeprom = NULL;
 bool vines_crossed = false;
 if (argc > first && !strcmp(argv[first], "--eeprom")) {
  if (++first == argc) return 2;
  eeprom = argv[first++];
 }
#endif
#ifdef CONFORMANCE_STATIC_CORE
#define LOAD(name) core.name=retro_##name;
 CORE_FUNCTIONS(LOAD)
#undef LOAD
#else
 if(argc<first+3)return 2;
#if defined(_WIN32)
 HMODULE module=LoadLibraryA(argv[first++]);if(!module){fprintf(stderr,"LoadLibrary failed: %lu\n",GetLastError());return 2;}
#define SYMBOL(name) GetProcAddress(module, name)
#else
 void *module=dlopen(argv[first++], RTLD_NOW | RTLD_LOCAL);
 if(!module){fprintf(stderr,"dlopen failed: %s\n",dlerror());return 2;}
#define SYMBOL(name) dlsym(module, name)
#endif
#define LOAD(name) core.name=(__typeof__(core.name))SYMBOL("retro_" #name);if(!core.name)return 2;
 CORE_FUNCTIONS(LOAD)
#undef LOAD
 if (capture_av)
  av_timing = (void (*)(struct core_av_timing_snapshot *))SYMBOL("retro_debug_av_timing");
#undef SYMBOL
#endif
 if(argc<first+2){fputs("runner [--timing-off] [--clock=1x|2x|4x] [--capture-av|--capture-video] [--single-controller] [--input CSV] [CORE] ROM FRAMES [capture.ppm]\n",stderr);return 2;}
 if (capture_scan) {
  scan_file = fopen("scan.gray", "wb");
  if (!scan_file) return 2;
 }
 if (capture_av) {
  if (!av_timing) {
   fputs("A/V capture requires a HEADLESS_BENCHMARK=1 core DLL\n", stderr);
   return 2;
  }
  audio_file = fopen("audio.pcm", "wb");
  timing_file = fopen("timing.csv", "w");
  if (!scan_file || !audio_file || !timing_file) return 2;
  fputs("field,audio_frames,clock,vi_boundary,rdp_deadline,dp_irq,rsp_dma,ai_completion,vi_origin,ai_divider,ai_status,ai_remaining,ai_queued\n", timing_file);
 }
 const char *path=argv[first++];unsigned limit=strtoul(argv[first++],NULL,10);frame_limit=limit;
 FILE *file=fopen(path,"rb");if(!file){perror(path);return 2;}fseek(file,0,SEEK_END);long length=ftell(file);rewind(file);
 void *rom=malloc(length);if(!rom || fread(rom,1,length,file)!=(size_t)length)return 2;fclose(file);
 core.set_environment(environment);core.set_video_refresh(video);core.set_audio_sample(audio);core.set_audio_sample_batch(audio_batch);core.set_input_poll(poll);core.set_input_state(input);core.init();
 if (single_controller) {
  for (unsigned port = 1; port < 4; ++port)
   core.set_controller_port_device(port, RETRO_DEVICE_NONE);
 }
 struct retro_game_info game={path,rom,(size_t)length,NULL};if(!core.load_game(&game)){fputs("load_game failed\n",stderr);return 2;}
#ifdef CONFORMANCE_DK64_VINES
 if (eeprom) {
  void *save = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
  file = fopen(eeprom, "rb");
  if (!file || !save || core.get_memory_size(RETRO_MEMORY_SAVE_RAM) < DK64_EEPROM_SIZE ||
      fread(save, 1, DK64_EEPROM_SIZE, file) != DK64_EEPROM_SIZE ||
      fgetc(file) != EOF || ferror(file)) {
   fputs("Expected a readable 2048-byte DK64 EEPROM\n", stderr);
   return 2;
  }
  fclose(file);
 }
#endif
 if (capture_scan) {
  if (vi_rate <= 0) {
   struct retro_system_av_info av;
   core.get_system_av_info(&av);
   fprintf(stderr, "AV_RATE 0 %.9f %.9f\n", av.timing.fps, av.timing.sample_rate);
  }
 }
 const char *checkpoint=getenv("N64EMU_CONFORMANCE_ROUNDTRIP_FRAME");
 unsigned checkpoint_frame=checkpoint?strtoul(checkpoint,NULL,10):0;
 const char *reset=getenv("N64EMU_CONFORMANCE_RESET_FRAME");
 unsigned reset_frame=reset?strtoul(reset,NULL,10):0;
 while(frames<limit && !done){
  core.run();++frames;
#ifdef CONFORMANCE_DK64_VINES
  if (dk64_crossed_vines(core.get_memory_data(RETRO_MEMORY_SYSTEM_RAM),
                        core.get_memory_size(RETRO_MEMORY_SYSTEM_RAM), frames)) {
   vines_crossed = true;
   break;
  }
#endif
  if (scan_file && fwrite(scanout, 1, sizeof(scanout), scan_file) != sizeof(scanout))
   capture_failed = true;
  if (capture_av) {
   struct core_av_timing_snapshot timing;
   av_timing(&timing);
   if (fprintf(timing_file,"%u,%" PRIu64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%u,%u,%u,%u,%u\n",
               frames,audio_frames,timing.clock,timing.vi_boundary,timing.rdp_deadline,timing.dp_irq,
               timing.rsp_dma,timing.ai_completion,timing.vi_origin,timing.ai_divider,timing.ai_status,
               timing.ai_remaining,timing.ai_queued) < 0)
    capture_failed = true;
  }
  if (capture_failed) break;
  if(frames==reset_frame){
   core.reset();fprintf(stderr,"CONFORMANCE soft reset frame=%u\n",frames);
  }
  if(frames==checkpoint_frame){
   size_t size=core.serialize_size();void *state=malloc(size);
   if(!state || !core.serialize(state,size) || !core.unserialize(state,size)){
    fputs("CONFORMANCE savestate roundtrip failed\n",stderr);free(state);return 3;
   }
   free(state);fprintf(stderr,"CONFORMANCE savestate roundtrip frame=%u bytes=%zu\n",frames,size);
  }
  if(frames%120==0){fprintf(stderr,"RUN frame=%u\n",frames);fflush(stderr);}
 }
 if(argc>first && capture){file=fopen(argv[first],"wb");if(file){fprintf(file,"P6\n%u %u\n255\n",capture_width,capture_height);fwrite(capture,3,(size_t)capture_width*capture_height,file);fclose(file);}}
 printf("CONFORMANCE frames=%u done=%d video=%ux%u\n",frames,done,capture_width,capture_height);fflush(stdout);
 core.unload_game();core.deinit();free(capture);free(rom);
 free(inputs);
 if (scan_file) capture_failed |= fclose(scan_file) != 0;
 if (capture_av) {
  capture_failed |= fclose(audio_file) != 0;
  capture_failed |= fclose(timing_file) != 0;
 }
#ifdef CONFORMANCE_DK64_VINES
 if (!vines_crossed) {
  fprintf(stderr, "DK64 missed the far bank after %u fields (%u of 3 vines grabbed)\n",
          frames, dk64_vines_grabbed);
  capture_failed = true;
 }
#endif
#if defined(_WIN32) && !defined(CONFORMANCE_STATIC_CORE)
 FreeLibrary(module);
#elif !defined(CONFORMANCE_STATIC_CORE)
 dlclose(module);
#endif
 return capture_failed ? 3 : 0;
}
