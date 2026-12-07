// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 变换反馈：真实 rp_state + rp_draw + rp_buf + Vulkan 后端（v30 nvn_gpu_xfb_set），读回捕获缓冲。
// 顶点着色器每个顶点往槽 0 写一项 (顶点号, 程序号, 0, 1)（shaders/xfb7.vert / xfb9.vert）。期望值按 NVN 语义手算，不跑被测实现：
//   段 1：Begin → 画顶点 0..2 → 结束通道 → 画 3..5（续写，不从头盖）→ 同一通道换程序画 0..2（续写）→ End → 再画（不捕获）
//   段 2：Begin（从头写）→ 画 3..5 → Pause；段 3：Resume → 画 0..2（跨命令段从段 2 停下处接着写）
//   段 4：End → DrawTransformFeedback（计数地址 = 控制缓冲槽 0，步长 16）：画 96 / 16 = 6 个点（xfb_points.vert：第 i 个点落在第 i 列）
#include "rp_exec.h"
#include "replay_pass_barrier_fixture.h"
#include "replay_single_layer_fixture.h"
#include "rp_state.h"
#include "rp_res.h"
#include "replay_view_track_fixture.h"
#include "rp_shader.h"
#include "nvn_unimpl.h"
#include "nvn_dirty.h"
#include "nvn_refl.h"
#include "vk_device.h"
#include "nvn_plat_vk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <stdalign.h>
#include <time.h>
extern uint64_t nvn_vk_dbg_dq_recs(void);
static nvn_gpu_err err;
static atomic_int retired;
#define REQUIRE(x) do { if(!(x)){fprintf(stderr,"assertion failed line %d: %s rc=%d why=%s\n",__LINE__,#x,err.rc.code,err.why);exit(2);} } while(0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
const char *const *nvn_plat_vk_instance_exts(uint32_t *n){*n=0;return NULL;}
VkResult nvn_plat_vk_surface_create(VkInstance i,void *w,VkSurfaceKHR *s){(void)i;(void)w;*s=VK_NULL_HANDLE;return VK_ERROR_EXTENSION_NOT_PRESENT;}
int nvn_plat_window_size(void *w,uint32_t *x,uint32_t *y){(void)w;(void)x;(void)y;return 0;}
void nvn_plat_safepoint(void){}
int nvn_plat_flag(const char *n,int d){(void)n;return d;}
void nvn_plat_log(int l,const char *c,const char *s){(void)l;fprintf(stderr,"[%s] %s\n",c?c:"",s?s:"");}
// 独立夹具没有平台抓帧目录。
const char *nvn_plat_dir(int which) { (void)which; return NULL; }
static void done(void *u,const nvn_gpu_done *d){(void)u;(void)d;}
static void retirement(void *u){(void)u;atomic_fetch_add(&retired,1);}
void rp_buf_reset(void);
static nvn_gpu_buf buffer(uint64_t bytes,const void *data){nvn_gpu_buf b=NULL;GPU(nvn_gpu_buf_create(bytes,NVN_GPU_MEM_SHARED,data,&b,&err));return b;}
static nvn_gpu_shader shader(const char *dir,const char *name,nvn_gpu_stage stage,const nvn_gpu_layout *layout){
 char path[1024];REQUIRE(snprintf(path,sizeof path,"%s/%s.spv",dir,name)<(int)sizeof path);
 FILE *f=fopen(path,"rb");REQUIRE(f);REQUIRE(!fseek(f,0,SEEK_END));long n=ftell(f);REQUIRE(n>0);rewind(f);
 void *data=malloc((size_t)n);REQUIRE(data);REQUIRE(fread(data,1,(size_t)n,f)==(size_t)n);fclose(f);
 nvn_gpu_shader_src s={0};s.stage=stage;s.kind=NVN_GPU_BLOB_SPIRV;s.entry="main";s.blob=data;s.bytes=(size_t)n;s.layout=layout;
 nvn_gpu_shader h=NULL;GPU(nvn_gpu_shader_load(&s,&h,&err));free(data);return h;
}
// Shader/pass/pool registration are controlled fixtures. The mirror allocator,
// sync_write GPU exclusion, address resolver, draw implementation and Vulkan are real.
int g_s2a_logfd=2,s2a_nvn_rast_flip;
enum { GUEST_BYTES = 0x3000, TF_OFF = 0x1000, TF_BYTES = 0x400, CTL_OFF = 0x2000, NE = 12 };   // 顶点在前 4 KiB；捕获缓冲从 4 KiB 起（看前 NE 项）；控制缓冲在 8 KiB
static alignas(4096) unsigned char guest[GUEST_BYTES];
static struct rp_prog prog7,prog9,progp,prognx,*cur;static p_set_rt target;static tex_t target_tex;
static nvn_gpu_view target_view;static nvn_gpu_cmd active;
static uint64_t serial=1;static unsigned emitted;static int pass_open,expect_no_draw;
// 计数缓冲数组里不许有 VK_NULL_HANDLE：规范允许，但 Adreno 830 原厂驱动读空句柄崩在录制线程（12-03 真机）。lavapipe 照收空句柄、
//   照常跑抓不住，所以截获驱动入口逐项核：backend 用 vkGetDeviceProcAddr 取 Begin/End 变换反馈，这里换成先核再转给真入口。
static PFN_vkCmdBeginTransformFeedbackEXT real_begin_tf; static PFN_vkCmdEndTransformFeedbackEXT real_end_tf;
// 计数范围里的槽都必须绑着捕获缓冲（Adreno 830 对范围里每个槽取已绑的捕获缓冲，没绑就崩）：截获绑定入口记下哪些槽绑过
static PFN_vkCmdBindTransformFeedbackBuffersEXT real_bind_tf; static unsigned tf_bound_mask, tf_ctr_unbound;
static VKAPI_ATTR void VKAPI_CALL chk_bind_tf(VkCommandBuffer cb,uint32_t f,uint32_t n,const VkBuffer *b,const VkDeviceSize *o,const VkDeviceSize *s){
 for(uint32_t i=0;i<n;i++) if(b[i]!=VK_NULL_HANDLE) tf_bound_mask|=1u<<(f+i);
 real_bind_tf(cb,f,n,b,o,s);}
static unsigned tf_ctr_calls, tf_ctr_null;
static void tf_ctr_check(uint32_t f,uint32_t n,const VkBuffer *b){tf_ctr_calls++;
 for(uint32_t i=0;i<n;i++) if(!(tf_bound_mask>>(f+i)&1)) tf_ctr_unbound++;
 if(!b){if(n)tf_ctr_null++;return;}for(uint32_t i=0;i<n;i++)if(b[i]==VK_NULL_HANDLE)tf_ctr_null++;}
static VKAPI_ATTR void VKAPI_CALL chk_begin_tf(VkCommandBuffer cb,uint32_t f,uint32_t n,const VkBuffer *b,const VkDeviceSize *o){tf_ctr_check(f,n,b);real_begin_tf(cb,f,n,b,o);}
static VKAPI_ATTR void VKAPI_CALL chk_end_tf(VkCommandBuffer cb,uint32_t f,uint32_t n,const VkBuffer *b,const VkDeviceSize *o){tf_ctr_check(f,n,b);real_end_tf(cb,f,n,b,o);}
PFN_vkVoidFunction __real_vkGetDeviceProcAddr(VkDevice d,const char *name);
PFN_vkVoidFunction __wrap_vkGetDeviceProcAddr(VkDevice d,const char *name){
 PFN_vkVoidFunction f=__real_vkGetDeviceProcAddr(d,name);
 if(f&&!strcmp(name,"vkCmdBindTransformFeedbackBuffersEXT")){real_bind_tf=(PFN_vkCmdBindTransformFeedbackBuffersEXT)f;return (PFN_vkVoidFunction)chk_bind_tf;}
 if(f&&!strcmp(name,"vkCmdBeginTransformFeedbackEXT")){real_begin_tf=(PFN_vkCmdBeginTransformFeedbackEXT)f;return (PFN_vkVoidFunction)chk_begin_tf;}
 if(f&&!strcmp(name,"vkCmdEndTransformFeedbackEXT")){real_end_tf=(PFN_vkCmdEndTransformFeedbackEXT)f;return (PFN_vkVoidFunction)chk_end_tf;}
 return f;}
void __real_nvn_gpu_draw(nvn_gpu_cmd c,const nvn_gpu_draw_args *a);
void __wrap_nvn_gpu_draw(nvn_gpu_cmd c,const nvn_gpu_draw_args *a){REQUIRE(!expect_no_draw);emitted++;__real_nvn_gpu_draw(c,a);}
uint64_t nvn_ga2ca(uint64_t a){return a;}
int nvn_dpool_base(const void *p,int t){(void)p;(void)t;return 0;}
const prog_t *nvn_prog_snap_get(uint64_t s,uint8_t k[6][8],uint8_t *o,uint8_t t[6]){(void)s;(void)k;(void)o;(void)t;return NULL;}
int rp_shader_resolve(const struct rp_shader_req *q,const struct rp_prog **o){(void)q;*o=cur;return 0;}
// 变换反馈用例只装载图形程序。
int rp_shader_resolve_compute(const struct rp_prog **out) { *out = NULL; return -1; }
int rp_depth_zero(void){return 0;}int rp_origin_lower_left(void){return 1;}
uint64_t rp_frame(void){return 1;}   // 固定帧号，与其他独立回放夹具一致
int rp_perf_active = 1;   // 宿主替身：打开 rp_perf_add 的内联门
void rp_perf_add_slow(int i,uint64_t n){(void)i;(void)n;}uint64_t rp_seg_serial(void){return serial;}
uint64_t rp_sub_serial(void){return serial;}uint64_t rp_sub_fence(void){return 1;}
int rp_fence_done(uint64_t f){(void)f;return 1;}
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last){rp_pass_flush(active);*last=serial;return active;}
void rp_occl_draw(nvn_gpu_cmd c){(void)c;}
// 回写登记走真 rp_buf（GPU 写排除：之后同一池页的 CPU 同步不盖捕获结果）；夹具不落回游戏内存，读回直接读镜像
static unsigned tf_reg;
int rp_post_gpu_write(uint64_t a,uint64_t n){uint64_t k;const int tf=a==(uint64_t)(uintptr_t)(guest+TF_OFF)&&n==TF_BYTES,ctl=a==(uint64_t)(uintptr_t)(guest+CTL_OFF)&&n==32;if(!tf&&!ctl)return 0;tf_reg+=tf;return rp_buf_gpu_write_note(a,n,&k)!=0;}
int rp_pool_find(uint64_t a,uint64_t n,const uint8_t **m,uint64_t *s){uint64_t base=(uint64_t)(uintptr_t)guest;if(a<base||n>sizeof guest||a-base>sizeof guest-n)return 0;if(m)*m=guest;if(s)*s=sizeof guest;return 1;}
// Deliberately untracked pool: every resolve resynchronizes CPU pages, so real
// rp_buf pending-GPU-write exclusion must protect the poisoned parameter bytes.
size_t nvn_dirty_page_size(void){return 4096;}uint64_t nvn_dirty_now(void){return 1;}
uint64_t nvn_dirty_mapping_generation(void){return 1;}int nvn_dirty_tracking_unreliable(void){return 1;}
const void *nvn_dirty_span(const void *a,size_t n){(void)a;(void)n;return NULL;}
long nvn_dirty_page_gens(const void *s,const void *a,size_t l,uint64_t *g,size_t n){(void)s;(void)a;(void)l;(void)g;(void)n;return -1;}
#include "replay_single_page_fixture.h"
// 本夹具不模拟真实块代号，按未知回退逐页路径。
int nvn_dirty_log_open(const void *s, uint64_t *i, uint64_t *c) { (void)s; (void)i; (void)c; return 0; }   // 本夹具没有脏页追加日志：回放核心走原路径
int nvn_dirty_log_read(const void *s, uint64_t i, uint64_t *c, void (*f)(void *, uintptr_t, uintptr_t), void *u) { (void)s; (void)i; (void)c; (void)f; (void)u; return 0; }
int nvn_dirty_page_armed(const void *s, const void *a) { (void)s; (void)a; return 0; }
void nvn_dirty_protect(const void *a,size_t n){(void)a;(void)n;}
void rp_view_pin_begin(void){}void rp_view_pin_end(void){}
nvn_gpu_view rp_view_by_id(int i,nvn_gpu_cmd c,tex_t *t){(void)i;(void)c;if (t) memset(t, 0, sizeof *t);return NULL;}
nvn_gpu_view rp_view_for(const tex_t *t, const view_t *v, nvn_gpu_cmd c) { (void)t; (void)v; (void)c; return NULL; }
uint32_t rp_storage_srgb_alias(uint32_t f) { (void)f; return 0; }
nvn_gpu_view rp_view_by_id_decl(int i,uint8_t t,uint8_t k,int e,nvn_gpu_cmd c,tex_t *o){(void)i;(void)t;(void)k;(void)e;(void)c;if (o) memset(o, 0, sizeof *o);return NULL;}
nvn_gpu_view rp_view_by_ubo_handle_decl(int i,uint8_t t,uint8_t k,nvn_gpu_cmd c,tex_t *o){return rp_view_by_id_decl(i,t,k,0,c,o);}   // 夹具不另判「没登记」：同 rp_view_by_id_decl 替身
void rp_decl_probe_begin(void){} int rp_decl_probe_end(void){return 0;}
nvn_gpu_pool_table rp_pool_table(nvn_gpu_cmd c,int samp,int base,uint32_t n,uint8_t dtt,uint8_t dcls,const char **why){(void)c;(void)samp;(void)base;(void)n;(void)dtt;(void)dcls;if(why)*why="pool_table_unresolved";return NULL;}   // 本夹具不出整池数组
nvn_gpu_samp rp_samp_by_id(int i){(void)i;return NULL;}
nvn_gpu_samp rp_samp_for_tex(int sid,int tid){(void)tid;return rp_samp_by_id(sid);}
nvn_gpu_samp rp_samp_or_default(int sid, int tid) { return rp_samp_for_tex(sid, tid); }   // 同 rp_samp_for_tex：替身不给默认采样器（产品 rp_res.c 没登记的号绑默认采样器）
nvn_gpu_samp rp_samp_for_const_handle(int sid,int tid,int pb,int pn){(void)pb;(void)pn;return rp_samp_for_tex(sid,tid);}   // 同 rp_samp_for_tex：替身不给默认采样器
// 夹具不提供查询采样器；请求该能力时返回不可用。
nvn_gpu_samp rp_sampler_for_query(void) { return NULL; }
uint32_t rp_fmt_caps(uint32_t f){return nvn_gpu_format_caps(f);}
int rp_tex_snap_by_id(int i,tex_t *t,view_t *v,int *h){(void)i;(void)t;(void)v;(void)h;return 0;}
uint64_t rp_tex_reg_gen(void){return 1;}uint64_t rp_tex_fact_sig(const uint64_t *h,int n,int b,int c){(void)h;(void)n;(void)b;(void)c;return 0;}
void rp_tex_mark_gpu_written(const tex_t *t){(void)t;}int rp_tex_debug_state(uint64_t s){(void)s;return 0;}
nvn_gpu_tex rp_tex_backend_by_serial(uint64_t s){(void)s;return NULL;}
const p_set_rt *rp_pass_target(void){return &target;}int rp_pass_slot_attached(int i){return i==0;}
void rp_pass_slot_size(int i,uint32_t *w,uint32_t *h){(void)i;*w=*h=64;}void rp_pass_noatt_size(uint32_t *w,uint32_t *h){(void)w;(void)h;}void rp_pass_note_draw(int d){(void)d;}
// #950 给 rp_draw.c 新加的通道依赖：中性替身（没有待折清除、不缩渲染区域）
int rp_pass_parked(void){return 0;}void rp_pass_prepare_draw(nvn_gpu_cmd c,uint32_t color_write_mask){(void)c;(void)color_write_mask;} void rp_pass_want_layered(nvn_gpu_cmd c, int layered) { (void)c; (void)layered; }void rp_pass_land_reads(nvn_gpu_cmd c,const rp_pass_read *ts,int n){(void)c;(void)ts;(void)n;}
void rp_pass_force_feedback(void) {}   // 高级混合每笔强制重拍（rp_draw.c）：本夹具不链 rp_pass.c，同 rp_pass_prepare_draw 补桩
static void pass(nvn_gpu_cmd c,int clear){nvn_gpu_pass_desc p={0};p.ncolor=1;p.color[0].view=target_view;p.color[0].load=clear?NVN_GPU_LOAD_CLEAR:NVN_GPU_LOAD_LOAD;p.color[0].store=NVN_GPU_STORE_STORE;p.color[0].clear.f[3]=1;p.w=p.h=64;p.layers=1;nvn_gpu_pass_begin(c,&p);pass_open=1;}
int rp_pass_begin(nvn_gpu_cmd c){if(!pass_open)pass(c,0);return 1;}void rp_pass_flush(nvn_gpu_cmd c){if(pass_open){nvn_gpu_pass_end(c);pass_open=0;}}

static void tf_state(int what){p_tf_state s={what,0,(uint64_t)(uintptr_t)(guest+CTL_OFF)};REQUIRE(rp_state_op(OP_TF_STATE,&s,sizeof s));}
static void use(struct rp_prog *p){cur=p;rp_pso_dirty=1;for(int i=0;i<6;i++)rp_args_dirty[i]=1;}
static void draw(nvn_gpu_cmd c,uint32_t first){p_draw a={0};a.prim=4;a.first=first;a.count=3;a.instances=1;rp_draw(c,&a,NULL,&a);}
static nvn_gpu_buf rb;
// 读回捕获缓冲的前 NE 项（镜像 → rb），与期望逐项比对；返回不符项数
static unsigned check(nvn_gpu_cmd c,const char *what,const float want[NE][2]){
 rp_pass_flush(c);nvn_gpu_buf mb=NULL;uint64_t mo=0;REQUIRE(rp_buf_resolve(c,(uint64_t)(uintptr_t)(guest+TF_OFF),TF_BYTES,&mb,&mo));
 nvn_gpu_copy_buf(c,mb,mo,rb,0,NE*16);
 nvn_gpu_rc rc=nvn_gpu_cmd_commit(c,serial,done,NULL,&err);if(!nvn_gpu_ok(rc)){fprintf(stderr,"FAIL %s: segment failed rc=%d why=%s\n",what,err.rc.code,err.why);return 1;}
 GPU(nvn_gpu_fence_wait(serial,5000000000ull,&err));
 const float *q=(const float *)(const void *)nvn_gpu_buf_cpu(rb);unsigned bad=0;
 for(int i=0;i<NE;i++){const float w[4]={want[i][0],want[i][1],0,want[i][1]?1.0f:0.0f};
  if(memcmp(q+4*i,w,sizeof w)){bad++;fprintf(stderr,"FAIL %s: entry %d = (%g,%g,%g,%g), want (%g,%g,%g,%g)\n",what,i,q[4*i],q[4*i+1],q[4*i+2],q[4*i+3],w[0],w[1],w[2],w[3]);}}
 return bad;
}
static nvn_gpu_cmd seg(void){GPU(nvn_gpu_cmd_begin(NULL,&active,&err));serial++;pass_open=0;return active;}
int main(int argc,char **argv){
 if(argc!=2)return 2;
 struct s2a_vk_device d;char why[256];
 if(s2a_vk_device_create(&d,why,sizeof why)){fprintf(stderr,"%s\n",why);return 2;}
 printf("device: %s\n",d.properties.deviceName);
 if(!d.transform_feedback_enabled){fprintf(stderr,"FAIL: device did not enable VK_EXT_transform_feedback\n");return 2;}
 nvn_gpu_open_desc od={0};od.host_device=&d;od.app_label="real-replay-xfb";GPU(nvn_gpu_open(&od,&err));
 nvn_gpu_caps caps;nvn_gpu_caps_get(&caps);REQUIRE(caps.caps&NVN_GPU_CAP_XFB);
 const char *dir=argv[1];
 memset(&prog7,0,sizeof prog7);prog7.sh[0]=shader(dir,"xfb7.vert",NVN_GPU_SH_VS,NULL);prog7.sh[1]=shader(dir,"quad.frag",NVN_GPU_SH_FS,NULL);prog7.attr_mask=3;prog7.color_out_mask=15;
 prog9=prog7;prog9.sh[0]=shader(dir,"xfb9.vert",NVN_GPU_SH_VS,NULL);
 progp=prog7;progp.sh[0]=shader(dir,"xfb_points.vert",NVN_GPU_SH_VS,NULL);progp.attr_mask=0;
 prognx=prog7;prognx.sh[0]=shader(dir,"noxfb.vert",NVN_GPU_SH_VS,NULL);   // 不声明 Xfb：捕获开着时这笔照画不捕获
 memset(guest,0,sizeof guest);
 float (*v)[8]=(float(*)[8])(void*)guest;const float xy[6][2]={{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};
 for(unsigned j=0;j<6;j++){v[j][0]=xy[j][0];v[j][1]=xy[j][1];v[j][3]=v[j][7]=1;}
 nvn_gpu_tex_desc td={0};td.d.target=NVN_TEXTURE_TARGET_2D;td.d.format=NVN_FORMAT_RGBA8;td.d.width=td.d.height=64;td.d.depth=td.d.levels=1;td.usage=NVN_GPU_TEX_RENDER;nvn_gpu_tex tex=NULL;GPU(nvn_gpu_tex_create(&td,&tex,&err));GPU(nvn_gpu_view_create(tex,NULL,&target_view,&err));rb=buffer(NE*16,NULL);
 memset(&target_tex,0,sizeof target_tex);target_tex.d=td.d;target_tex.serial=1;memset(&target,0,sizeof target);target.n=1;target.color[0]=&target_tex;
 rp_state_reset();rp_draw_reset();nvn_unimpl_reset();rp_S.nattr=2;rp_S.nstream=1;rp_S.attr[0].fmt=rp_S.attr[1].fmt=NVN_FORMAT_RGBA32F;rp_S.attr[1].offset=16;rp_S.stream[0].stride=32;rp_S.vbuf[0].address=(uint64_t)(uintptr_t)guest;rp_S.vbuf[0].size=192;rp_S.color.logic_op=3;rp_S.chmask.mask=15;rp_S.poly.mode=NVN_POLYGON_MODE_FILL;
 p_tf_bind b={0,0,(uint64_t)(uintptr_t)(guest+TF_OFF),TF_BYTES};REQUIRE(rp_state_op(OP_TF_BIND,&b,sizeof b));
 // 段 1
 nvn_gpu_cmd c=seg();pass(c,1);use(&prog7);
 tf_state(0);draw(c,0);use(&prognx);draw(c,0);use(&prog7);rp_pass_flush(c);draw(c,3);use(&prog9);draw(c,0);tf_state(1);use(&prog7);draw(c,0);   // 第二笔的管线没声明 Xfb：不开始捕获、捕获结果不变
 const float w1[NE][2]={{0,7},{1,7},{2,7},{3,7},{4,7},{5,7},{0,9},{1,9},{2,9}};
 unsigned bad=check(c,"segment 1 (resume across pass / pipeline change, stop at End)",w1);
 // 段 2、3
 c=seg();tf_state(0);draw(c,3);tf_state(2);rp_pass_flush(c);
 nvn_gpu_rc rc=nvn_gpu_cmd_commit(c,serial,done,NULL,&err);if(!nvn_gpu_ok(rc)){fprintf(stderr,"FAIL segment 2 rc=%d why=%s\n",err.rc.code,err.why);bad++;}
 c=seg();tf_state(3);draw(c,0);
 const float w3[NE][2]={{3,7},{4,7},{5,7},{0,7},{1,7},{2,7},{0,9},{1,9},{2,9}};
 bad+=check(c,"segments 2-3 (Begin restarts, Resume continues in a new segment)",w3);
 // 段 4：按捕获量画
 c=seg();pass(c,1);tf_state(1);use(&progp);rp_S.nattr=0;rp_S.stream[0].stride=16;
 {p_draw a={0};a.prim=0;a.count=1;a.instances=1;a.tfc=(uint64_t)(uintptr_t)(guest+CTL_OFF);rp_draw(c,&a,NULL,&a);}
 rp_pass_flush(c);nvn_gpu_buf pb=buffer(16384,NULL);nvn_gpu_copy_tex_buf(c,tex,0,0,NULL,pb,0,256,16384);
 rc=nvn_gpu_cmd_commit(c,serial,done,NULL,&err);
 if(!nvn_gpu_ok(rc)){fprintf(stderr,"FAIL segment 4 rc=%d why=%s\n",err.rc.code,err.why);bad++;}
 else{GPU(nvn_gpu_fence_wait(serial,5000000000ull,&err));const uint8_t *q=nvn_gpu_buf_cpu(pb);unsigned red=0,first_bad=0;int lo=64,hi=-1;
  for(int i=0;i<64*64;i++)if(q[4*i]==255&&q[4*i+1]==0){red++;int x=i%64;if(x<lo)lo=x;if(x>hi)hi=x;}
  if(red!=6||lo!=0||hi!=5){first_bad=1;fprintf(stderr,"FAIL segment 4 (DrawTransformFeedback): %u red points in columns %d..%d, want 6 in 0..5\n",red,lo,hi);}
  bad+=first_bad;}
 const unsigned tfc_skips=(unsigned)nvn_unimpl_count("draw","transform_feedback_count");
 if(tfc_skips){fprintf(stderr,"FAIL: transform_feedback_count skipped %u\n",tfc_skips);bad++;}
 const unsigned skipped=(unsigned)nvn_unimpl_count("draw","transform_feedback_active");
 if(!tf_ctr_calls||tf_ctr_null||tf_ctr_unbound){fprintf(stderr,"FAIL: Begin/End transform feedback calls %u (want > 0), VK_NULL_HANDLE counter buffers %u, counter slots without a bound transform feedback buffer %u (both want 0; Adreno 830 crashes)\n",tf_ctr_calls,tf_ctr_null,tf_ctr_unbound);bad++;}
 if(emitted!=8||skipped||tf_reg<3){fprintf(stderr,"FAIL: draws emitted %u (want 8), transform_feedback_active skips %u, writeback registrations %u (want >= 3)\n",emitted,skipped,tf_reg);bad++;}
 rp_draw_reset();rp_buf_reset();nvn_gpu_shader_release(prognx.sh[0]);nvn_gpu_shader_release(prog7.sh[0]);nvn_gpu_shader_release(prog9.sh[0]);nvn_gpu_shader_release(progp.sh[0]);nvn_gpu_buf_release(pb,NULL,NULL);nvn_gpu_shader_release(prog7.sh[1]);nvn_gpu_view_release(target_view);nvn_gpu_tex_release(tex);
 int t=atomic_load(&retired)+1;nvn_gpu_buf_release(rb,retirement,NULL);struct timespec pause={0,1000000};for(int i=0;i<5000&&atomic_load(&retired)<t;i++)nanosleep(&pause,NULL);
 GPU(nvn_gpu_close(5000000000ull,&err));REQUIRE(!s2a_vk_device_destroy(&d,1));
 printf("%s replay transform feedback: %u bad entries, draws %u, writeback registrations %u, Begin/End calls %u with null counter buffers %u, unbound counter slots %u\n",bad?"FAIL":"PASS",bad,emitted,tf_reg,tf_ctr_calls,tf_ctr_null,tf_ctr_unbound);
 return bad?1:0;
}
