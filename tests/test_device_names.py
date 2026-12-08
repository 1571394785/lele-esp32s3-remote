"""Exercise real name storage, HTTP handler, escaping and OLED device-row highlighting."""
from pathlib import Path
import re,subprocess,tempfile
root=Path(__file__).resolve().parents[1]
web=(root/'main/web_control.c').read_text(encoding='utf-8')
mode=(root/'main/mode_manager.c').read_text(encoding='utf-8')
display=(root/'main/app_display.c').read_text(encoding='utf-8')
def extract(source,name):
 m=re.search(r'^(?:static )?[^\n]+\b'+name+r'\([^;]*?\)\n\{',source,re.M);assert m,name
 i=m.end();depth=1
 while depth:
  depth+=(source[i]=='{')-(source[i]=='}');i+=1
 return source[m.start():i]
headers={
'esp_err.h':'#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n#define ESP_ERR_INVALID_ARG -2\n#define ESP_ERR_NVS_NOT_FOUND -3\n',
'nvs.h':'''#pragma once
#include <stddef.h>
typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
int nvs_open(const char*,int,int*);
int nvs_get_blob(int,const char*,void*,size_t*);
int nvs_set_blob(int,const char*,const void*,size_t);
int nvs_commit(int);
void nvs_close(int);
''',
'freertos/FreeRTOS.h':'''#pragma once
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
'''}
harness=r'''
#include <assert.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "device_names.c"
#include "mode_manager.h"
#include "custom_mode.h"
#define ESP_ERR_NO_MEM -4
#define ESP_RETURN_ON_ERROR(expr,...) do{int r=(expr);if(r)return r;}while(0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define OLED_WIDTH 128
#define TAG "test"
#define HTTPD_400_BAD_REQUEST 400
static unsigned char saved[512],pending[512];static size_t saved_len,pending_len;
static bool fail_set,fail_commit;
static uint8_t saved_modes,pending_modes;
int nvs_get_u8(int h,const char*k,uint8_t*v){assert(h==2&&!strcmp(k,"visible_modes"));if(!saved_modes)return ESP_ERR_NVS_NOT_FOUND;*v=saved_modes;return 0;}
int nvs_set_u8(int h,const char*k,uint8_t v){assert(h==2&&!strcmp(k,"visible_modes"));if(fail_set)return ESP_FAIL;pending_modes=v;return 0;}
int nvs_open(const char*n,int m,int*h){if(!strcmp(n,"remote")){*h=2;return 0;}assert(!strcmp(n,"devnames"));*h=1;return m==0&&!saved_len?ESP_ERR_NVS_NOT_FOUND:0;}
int nvs_get_blob(int h,const char*k,void*d,size_t*n){(void)h;assert(!strcmp(k,"names"));if(!saved_len)return -3;assert(*n>=saved_len);memcpy(d,saved,saved_len);*n=saved_len;return 0;}
int nvs_set_blob(int h,const char*k,const void*d,size_t n){(void)h;(void)k;if(fail_set)return -1;memcpy(pending,d,n);pending_len=n;return 0;}
int nvs_commit(int h){if(fail_commit)return -1;if(h==2){saved_modes=pending_modes;return 0;}memcpy(saved,pending,pending_len);saved_len=pending_len;return 0;}
void nvs_close(int h){(void)h;}
typedef struct {const char*body;int status;} httpd_req_t;
static int receive_post_body(httpd_req_t*r,char**out){*out=malloc(strlen(r->body)+1);strcpy(*out,r->body);return 0;}
static int httpd_resp_send_err(httpd_req_t*r,int status,const char*m){(void)m;r->status=status;return 0;}
static int httpd_resp_send_500(httpd_req_t*r){r->status=500;return 0;}
static int send_save_redirect(httpd_req_t*r,const char*t){assert(!strcmp(t,"wifi")||!strcmp(t,"modes"));r->status=303;return 0;}
static int httpd_resp_set_status(httpd_req_t*r,const char*s){r->status=atoi(s);return 0;}
static int httpd_resp_sendstr(httpd_req_t*r,const char*s){(void)r;(void)s;return 0;}
static char page_html[40000];
static int httpd_resp_set_type(httpd_req_t*r,const char*t){(void)r;(void)t;return 0;}
static int httpd_resp_sendstr_chunk(httpd_req_t*r,const char*t){(void)r;if(t){assert(strlen(page_html)+strlen(t)<sizeof(page_html));strcat(page_html,t);}return 0;}
const char*custom_mode_get_wifi_ssid(void){return "Home";}
const char*custom_mode_get_wifi_password(void){return "";}
bool custom_mode_get_button_config(button_key_t k,custom_button_config_t*c){(void)k;memset(c,0,sizeof(*c));return true;}
static uint32_t s_device_scroll_step;
static unsigned marquee_calls;
static int ssd1306_draw_text16_marquee(int page,int col,int width,const char*t,uint32_t step){(void)page;(void)col;(void)width;(void)t;(void)step;++marquee_calls;return 0;}
static int invert_page,arrow_page;
static int ssd1306_text16_width(const char*t){return (int)strlen(t)*8;}
static int last_text_column;
static int ssd1306_draw_text16(int page,int col,const char*t){(void)page;(void)t;last_text_column=col;return 0;}
static int ssd1306_fill_rect(int x,int y,int w,int h,bool on){assert(x==2&&w>=2&&w<=5&&h==1&&on);arrow_page=(y/16)*2;return 0;}
static int ssd1306_draw_scrollbar(int a,int b,int c,int d,int e){(void)a;(void)b;(void)c;(void)d;(void)e;return 0;}
static int ssd1306_invert_area(int a,int b,int c,int d){(void)b;(void)c;(void)d;invert_page=a;return 0;}
'''
tests=r'''
static void expect(unsigned slot,const char*value){char out[49];device_names_get(slot,out,sizeof(out));assert(!strcmp(out,value));}
int main(void){
 assert(!device_names_init());expect(0,"设备1");expect(2,"设备3");expect(5,"设备6");
 const struct { uint32_t version; char names[3][49]; } legacy = {1, {"旧手机","旧电脑","旧平板"}};
 memcpy(saved,&legacy,sizeof(legacy));saved_len=sizeof(legacy);
 assert(!device_names_init());expect(0,"旧手机");expect(1,"旧电脑");expect(2,"旧平板");
 expect(3,"设备4");expect(4,"设备5");expect(5,"设备6");
 char names[DEVICE_NAME_COUNT][DEVICE_NAME_BYTES+1]={" iPhone ","办公电脑","客厅电脑"};
 assert(!device_names_save(names));expect(0,"iPhone");
 memset(s_names,0,sizeof(s_names));assert(!device_names_init());expect(1,"办公电脑");
 // Invalid batch or a failed write must retain all saved names.
 strcpy(names[1],"bad\nname");assert(device_names_save(names)==ESP_ERR_INVALID_ARG);expect(0,"iPhone");
 strcpy(names[1],"新电脑");fail_commit=true;assert(device_names_save(names)!=0);expect(1,"办公电脑");
 fail_commit=false;assert(!device_names_init());expect(1,"办公电脑");
 fail_set=true;assert(device_names_save(names)!=0);fail_set=false;expect(1,"办公电脑");
 strcpy(names[1],"12345678901234567");assert(device_names_save(names)==ESP_ERR_INVALID_ARG);
 strcpy(names[1],"\xc0\xaf");assert(device_names_save(names)==ESP_ERR_INVALID_ARG);
 strcpy(names[1],"中文中文中文中文中文中文中文中文");assert(!device_names_save(names));
 // URL encoding, all-name save, HTML attribute escaping, and POST validation.
 httpd_req_t req={"device1=iPhone&device2=%E5%8A%9E%E5%85%AC%E7%94%B5%E8%84%91&device3=Alice%27s+PC&device4=Tablet&device5=&device6=Laptop",0};
 assert(!save_devices_post_handler(&req)&&req.status==303);expect(1,"办公电脑");expect(2,"Alice's PC");expect(3,"Tablet");expect(4,"设备5");expect(5,"Laptop");
 char escaped[100];html_attr_escape(escaped,sizeof(escaped),"'\"<>&");assert(!strcmp(escaped,"&#39;&quot;&lt;&gt;&amp;"));
 req=(httpd_req_t){"device1=bad&device2=ok",0};save_devices_post_handler(&req);assert(req.status==400);expect(0,"iPhone");
 req=(httpd_req_t){"device1=12345678901234567&device2=ok&device3=ok&device4=ok&device5=ok&device6=ok",0};save_devices_post_handler(&req);assert(req.status==400);expect(0,"iPhone");
 req=(httpd_req_t){"device1=%E5%8A%9E%E5%85%AC&device2=ok&device3=ok&device4=ok&device5=ok&device6=ok",0};fail_commit=true;save_devices_post_handler(&req);fail_commit=false;assert(req.status==500);expect(0,"iPhone");
 memset(s_names,0,sizeof(s_names));assert(!device_names_init());expect(2,"Alice's PC");expect(3,"Tablet");expect(4,"设备5");expect(5,"Laptop");
 const button_key_t shared_keys[]={BUTTON_KEY_UP,BUTTON_KEY_DOWN,BUTTON_KEY_LEFT,
                                  BUTTON_KEY_RIGHT,BUTTON_KEY_FUNC2,BUTTON_KEY_FUNC3};
 for(size_t i=0;i<sizeof(shared_keys)/sizeof(shared_keys[0]);i++){
  s_pc_right_held=false;mode_action_t pc=make_action(APP_MODE_DOUYIN_PC,shared_keys[i]);
  s_pc_right_held=false;mode_action_t ipad=make_action(APP_MODE_DOUYIN_CLASS,shared_keys[i]);
  assert(pc.type==ipad.type&&pc.value==ipad.value&&pc.modifier==ipad.modifier);
 }
 mode_action_t shortcut=make_action(APP_MODE_DOUYIN_CLASS,BUTTON_KEY_FUNC4);
 assert(shortcut.type==MODE_ACTION_KEYBOARD_KEY&&shortcut.modifier==0x08&&shortcut.value==0x2B);
 assert(make_action(APP_MODE_DOUYIN_PC,BUTTON_KEY_FUNC4).type==MODE_ACTION_NONE);
 load_visible_modes();
 assert(s_menu_mode_count==7 && s_menu_modes[1]==APP_MODE_MEDIA_CTRL &&
        s_menu_modes[5]==APP_MODE_DOUYIN_CLASS && s_menu_modes[6]==APP_MODE_ETS2_HEAD);
 req=(httpd_req_t){"submitted=1",0};save_modes_post_handler(&req);assert(req.status==400);
 assert(mode_manager_get_visible_modes()==DEFAULT_VISIBLE_MODES);
 req=(httpd_req_t){"mode1=1&mode6=1&submitted=1",0};
 assert(!save_modes_post_handler(&req)&&req.status==303);
 load_visible_modes();
 assert(mode_manager_get_visible_modes()==((1<<1)|(1<<6)));
 assert(s_menu_mode_count==3 && s_menu_modes[0]==APP_MODE_DOUYIN_IOS &&
        s_menu_modes[1]==APP_MODE_MOUSE && s_menu_modes[2]==APP_MODE_ETS2_HEAD);
 assert(mode_menu_index(APP_MODE_MOUSE)==1&&mode_menu_index(APP_MODE_DOUYIN_PC)==0);
 req=(httpd_req_t){"mode0=1&submitted=1",0};fail_commit=true;
 save_modes_post_handler(&req);fail_commit=false;assert(req.status==500);
 assert(mode_manager_get_visible_modes()==((1<<1)|(1<<6)));
 assert(!root_get_handler(&req));
 assert(strstr(page_html,"name='mode7'")&&strstr(page_html,"抖音上课摸鱼"));
 assert(!strstr(page_html,"autofocus"));
 assert(strstr(page_html,"id='nav_update'")&&strstr(page_html,"id='ota_pin'"));
 assert(strstr(page_html,"/ota/upload")&&strstr(page_html,"/ota/server")&&strstr(page_html,"X-OTA-PIN"));
 assert(strstr(page_html,"<input readonly data-editable type='text' name='wifi_pass'"));
 assert(strstr(page_html,"<input readonly data-editable name='device1'"));
 assert(strstr(page_html,"<textarea readonly data-editable name='url_"));
 assert(strstr(page_html,"id='nav_modes'")&&strstr(page_html,"action='/save_modes'"));
 assert(strstr(page_html,"name='mode1' value='1' checked")&&strstr(page_html,"name='mode0' value='1'>"));
 assert(strstr(page_html,"action='/save_devices'")&&strstr(page_html,"name='device1'")&&strstr(page_html,"name='device3'"));
 for(unsigned i=1;i<=6;++i){
  char field[20];snprintf(field,sizeof(field),"name='device%u'",i);
  assert(strstr(page_html,field));
 }
 assert(!strstr(page_html,"name='device7'"));
 assert(strstr(page_html,"value='Alice&#39;s PC'"));
 unsigned forms=0;bool in_form=false;
 for(char*p=page_html;*p;++p){if(!strncmp(p,"<form ",6)){assert(!in_form);in_form=true;++forms;}if(!strncmp(p,"</form>",7)){assert(in_form);in_form=false;}}
 assert(forms==4&&!in_form);
 mode_view_t view={.show_devices=true,.active_device=0,.selected=2,.item_count=3,.items={"iPhone","电脑","平板"}};
 assert(!draw_menu_list(&view,0));assert(invert_page==2&&arrow_page==6);
 view.active_device=1;assert(!draw_menu_list(&view,0));assert(invert_page==4&&arrow_page==6);
 view.blink_selected=true;invert_page=-1;arrow_page=-1;
 assert(!draw_menu_list(&view,500));assert(invert_page==-1&&arrow_page==6);
 assert(!draw_menu_list(&view,1000));assert(invert_page==4);
 view.blink_selected=false;invert_page=-1;
 assert(!draw_menu_list(&view,1500));assert(invert_page==4);
 view.item_count=6;view.show_scrollbar=true;
 view.items[3]="设备4";view.items[4]="设备5";view.items[5]="设备6";
 view.selected=5;view.active_device=0;invert_page=-1;arrow_page=-1;
 assert(!draw_menu_list(&view,0));assert(invert_page==-1&&arrow_page==6);
 view.active_device=5;
 assert(!draw_menu_list(&view,0));assert(invert_page==6&&arrow_page==6);
 view.selected=0;invert_page=-1;
 assert(!draw_menu_list(&view,0));assert(invert_page==-1&&arrow_page==2);
 view=(mode_view_t){.show_network_update=true,.selected=1,.item_count=2,
                    .items={"v0.3.0","build-123456-1-abcdef0"}};
 marquee_calls=0;invert_page=-1;arrow_page=-1;
 assert(!draw_menu_list(&view,0));
 assert(marquee_calls==2&&invert_page==4&&arrow_page==-1);
 view=(mode_view_t){.settings_version="v0.3.2",.settings_version_row=0,.item_count=1,.items={"更新"}};
 marquee_calls=0;
 assert(!draw_menu_list(&view,0));
 assert(marquee_calls==0&&last_text_column==80);
 view.settings_version="version-long-enough-to-scroll";
 assert(!draw_menu_list(&view,0));
 assert(marquee_calls==1);
 assert(!device_names_reset());assert(!device_names_init());expect(0,"设备1");expect(1,"设备2");expect(5,"设备6");
 puts("PASS: names survive cold boot, UTF-8/limits, atomic batch save, NVS failures, form decoding/errors, HTML escaping, marquee and active-row inversion");
}
'''
with tempfile.TemporaryDirectory(prefix='device_names_test_') as d:
 t=Path(d)
 for name,value in headers.items():p=t/name;p.parent.mkdir(parents=True,exist_ok=True);p.write_text(value)
 constants=web[web.index('static const button_key_t WEB_KEYS[]'):web.index('static int hex_value')]
 funcs=constants+'\n'+'\n'.join(extract(web,n) for n in ['hex_value','url_decode_range','find_param','html_attr_escape','save_devices_post_handler','save_modes_post_handler','root_get_handler'])+'\n'+extract(display,'draw_menu_list')
 mode_defs=mode[mode.index('#define NVS_NAMESPACE'):mode.index('typedef enum {\n    MENU_PAGE_ROOT')]+mode[mode.index('static const char * const MODE_NAMES'):mode.index('static const char * const MODE_ACTIONS')]
 mode_defs+=extract(mode,'load_visible_modes')+'\nstatic bool s_pc_right_held;\n'+extract(mode,'make_action')
 (t/'test.c').write_text(harness+mode_defs+funcs+tests,encoding='utf-8')
 subprocess.run(['gcc','-std=gnu11','-Wall','-Wextra','-Werror','-I',str(t),'-I',str(root/'main'),str(t/'test.c'),'-o',str(t/'test.exe')],check=True)
 subprocess.run([str(t/'test.exe')],check=True)
