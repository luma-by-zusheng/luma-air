/* Shared automatic LAN executor for Air Wi-Fi and BLE Gateway.
 * All target/action/credential data is compiled from the existing HA registry.
 * It does not require cloud access, a wall clock, or a PC while executing. */
#include "air_offline.h"
#include "air_offline_confirm.h"
#include "air_offline_plan.h"
#include "miio/luma_miio.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static offline_config_t config;
static SemaphoreHandle_t io;
static unsigned confirmed, uncertain, preflight_failed, executed_steps;
static uint32_t last_duration_ms;
static const char *last_result="never";

esp_err_t air_offline_init(void)
{
    io=xSemaphoreCreateMutex();
    if(!io)return ESP_ERR_NO_MEM;
    nvs_handle_t nvs;
    esp_err_t err=nvs_open("auto_lan",NVS_READONLY,&nvs);
    if(err==ESP_ERR_NVS_NOT_FOUND)return ESP_OK;
    if(err!=ESP_OK)return err;
    size_t n=sizeof(config);
    err=nvs_get_blob(nvs,"config",&config,&n);
    nvs_close(nvs);
    if(err!=ESP_OK||n!=sizeof(config)||config.schema!=OFFLINE_SCHEMA||
       config.device_count>OFFLINE_DEVICES||config.scene_count>OFFLINE_SCENES)memset(&config,0,sizeof(config));
    return ESP_OK;
}
bool air_offline_ready(void){return io&&config.schema==OFFLINE_SCHEMA&&config.device_count;}
bool air_offline_supports(const char *json)
{
    if(!air_offline_ready()||xSemaphoreTake(io,0)!=pdTRUE)return false;
    cJSON *actions=cJSON_Parse(json);offline_step_t steps[OFFLINE_STEPS];unsigned count=0;
    bool ok=offline_plan(&config,actions,steps,&count);
    cJSON_Delete(actions);xSemaphoreGive(io);return ok;
}
const char *air_offline_save(const cJSON *doc)
{
    if(!io||xSemaphoreTake(io,pdMS_TO_TICKS(10))!=pdTRUE)return "busy";
    offline_config_t *next=calloc(1,sizeof(*next));
    const char *error=NULL;
    if(!next)error="memory";
    else if(!offline_config_parse(doc,next))error="invalid_manifest";
    else if(memcmp(&config,next,sizeof(config))){
        nvs_handle_t nvs;esp_err_t err=nvs_open("auto_lan",NVS_READWRITE,&nvs);
        if(err==ESP_OK){err=nvs_set_blob(nvs,"config",next,sizeof(*next));if(err==ESP_OK)err=nvs_commit(nvs);nvs_close(nvs);}
        if(err!=ESP_OK)error="nvs_write_failed";else config=*next;
    }
    if(next){memset(next,0,sizeof(*next));free(next);}xSemaphoreGive(io);return error;
}
static int connect_device(const offline_device_t *d)
{
    int fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
    if(fd<0)return -1;
    struct timeval timeout={.tv_sec=0,.tv_usec=700000};
    struct sockaddr_in peer={.sin_family=AF_INET,.sin_port=htons(54321)};
    if(inet_pton(AF_INET,d->ip,&peer.sin_addr)!=1||
       setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout))||
       setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout))||
       connect(fd,(struct sockaddr*)&peer,sizeof(peer))){close(fd);return -1;}
    return fd;
}
static bool hello(int fd,uint32_t did,uint32_t *stamp)
{
    uint8_t packet[32],reply[64];luma_miio_hello_request_build(packet);
    if(send(fd,packet,32,0)!=32)return false;
    int n=recv(fd,reply,sizeof(reply),0);luma_miio_header_t h;
    if(n!=32||!luma_miio_packet_parse(reply,(size_t)n,&h,NULL,NULL)||h.device_id!=did)return false;
    *stamp=h.stamp;return true;
}
/* Discovery only proposes an address. The subsequent authenticated property
 * read must succeed with the stored token before that address is trusted. */
static bool rediscover(offline_device_t *d)
{
    esp_netif_ip_info_t net;esp_netif_t *sta=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if(!sta||esp_netif_get_ip_info(sta,&net)!=ESP_OK||!net.ip.addr)return false;
    int fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);if(fd<0)return false;
    int enabled=1;struct timeval t={.tv_sec=0,.tv_usec=150000};
    struct sockaddr_in source={.sin_family=AF_INET,.sin_addr.s_addr=net.ip.addr};
    struct sockaddr_in peer={.sin_family=AF_INET,.sin_port=htons(54321),.sin_addr.s_addr=net.ip.addr|~net.netmask.addr};
    bool found=false;
    if(setsockopt(fd,SOL_SOCKET,SO_BROADCAST,&enabled,sizeof(enabled))||setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&t,sizeof(t))||
       setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&t,sizeof(t))||bind(fd,(struct sockaddr*)&source,sizeof(source)))goto done;
    uint8_t request[32];luma_miio_hello_request_build(request);
    if(sendto(fd,request,32,0,(struct sockaddr*)&peer,sizeof(peer))!=32)goto done;
    int64_t end=esp_timer_get_time()+1200000;
    while(esp_timer_get_time()<end){
        uint8_t response[64];socklen_t size=sizeof(peer);int n=recvfrom(fd,response,sizeof(response),0,(struct sockaddr*)&peer,&size);
        luma_miio_header_t h;
        if(n==32&&peer.sin_port==htons(54321)&&
           (peer.sin_addr.s_addr&net.netmask.addr)==(net.ip.addr&net.netmask.addr)&&
           luma_miio_packet_parse(response,32,&h,NULL,NULL)&&h.device_id==d->did){
            inet_ntop(AF_INET,&peer.sin_addr,d->ip,sizeof(d->ip));found=true;break;
        }
    }
done:close(fd);return found;
}
static bool request(int fd,const offline_device_t *d,uint32_t stamp,uint32_t id,
                    luma_miio_prop_value_t *props,unsigned count,bool write)
{
    char json[512];uint8_t packet[576],reply[768];size_t n=0,plain=0,payload_size=0;
    luma_miio_prop_ref_t refs[3];for(unsigned i=0;i<count;++i)refs[i]=(luma_miio_prop_ref_t){props[i].siid,props[i].piid};
    bool built=write?luma_miio_build_set_properties(id,props,count,json,sizeof(json)):
                     luma_miio_build_get_properties(id,refs,count,json,sizeof(json));
    if(!built||!luma_miio_command_packet_build(d->did,stamp,d->token,json,packet,sizeof(packet),&n)||send(fd,packet,n,0)!=(int)n)return false;
    int got=recv(fd,reply,sizeof(reply),0);luma_miio_header_t h;const uint8_t *payload;
    if(got<=32||!luma_miio_packet_parse(reply,(size_t)got,&h,&payload,&payload_size)||h.device_id!=d->did||
       !luma_miio_packet_verify_checksum(reply,(size_t)got,d->token)||
       !luma_miio_payload_decrypt(payload,payload_size,d->token,reply,sizeof(reply),&plain))return false;
    cJSON *root=cJSON_ParseWithLength((char*)reply,plain+1), *values=cJSON_GetObjectItemCaseSensitive(root,"result");
    const cJSON *rid=cJSON_GetObjectItemCaseSensitive(root,"id");
    bool ok=cJSON_IsNumber(rid)&&rid->valuedouble==id&&!cJSON_GetObjectItemCaseSensitive(root,"error")&&
        cJSON_IsArray(values)&&cJSON_GetArraySize(values)==(int)count;
    for(unsigned i=0;ok&&i<count;++i){
        const cJSON *row=cJSON_GetArrayItem(values,i),*code=cJSON_GetObjectItemCaseSensitive(row,"code"),
            *si=cJSON_GetObjectItemCaseSensitive(row,"siid"),*pi=cJSON_GetObjectItemCaseSensitive(row,"piid"),*v=cJSON_GetObjectItemCaseSensitive(row,"value");
        ok=cJSON_IsNumber(code)&&code->valuedouble==0&&cJSON_IsNumber(si)&&si->valuedouble==props[i].siid&&
            cJSON_IsNumber(pi)&&pi->valuedouble==props[i].piid;
        if(ok&&!write){
            if(props[i].type==LUMA_MIIO_VALUE_BOOL){ok=cJSON_IsBool(v);if(ok)props[i].value=cJSON_IsTrue(v);}
            else {ok=cJSON_IsNumber(v)&&v->valuedouble>=0&&v->valuedouble<=10000&&v->valuedouble==(int)v->valuedouble;if(ok)props[i].value=v->valueint;}
        }
    }
    cJSON_Delete(root);return ok;
}
typedef struct { luma_miio_prop_value_t desired[3],before[3];unsigned count;uint32_t stamp; } prepared_t;
static prepared_t prepared[OFFLINE_STEPS]; /* serialized by io, never on task stack */

typedef struct { const offline_device_t *device; prepared_t *prepared; int fd; uint32_t id; } confirm_context_t;

static void write_once(void *context)
{
    confirm_context_t *c=context;
    /* A lost acknowledgement does not prove that the write was lost. */
    (void)request(c->fd,c->device,c->prepared->stamp,c->id,
                  c->prepared->desired,c->prepared->count,true);
}

static bool readback_matches(void *context,unsigned attempt)
{
    confirm_context_t *c=context;prepared_t *p=c->prepared;
    if(attempt){
        /* A delayed write reply can otherwise be mistaken for the read reply. */
        if(c->fd>=0)close(c->fd);
        c->fd=connect_device(c->device);
    }
    if(c->fd<0||!request(c->fd,c->device,p->stamp,c->id+1+attempt,
                         p->before,p->count,false))return false;
    for(unsigned k=0;k<p->count;++k)
        if(p->before[k].value!=p->desired[k].value)return false;
    return true;
}

static void wait_for_readback(void *context)
{
    (void)context;
    vTaskDelay(pdMS_TO_TICKS(150));
}

air_offline_result_t air_offline_execute(const char *json,bool read_only)
{
    if(!air_offline_ready())return OFFLINE_NOT_HANDLED;
    if(xSemaphoreTake(io,pdMS_TO_TICKS(10))!=pdTRUE)return OFFLINE_BUSY;
    int64_t started=esp_timer_get_time();air_offline_result_t result=OFFLINE_NOT_HANDLED;
    offline_step_t steps[OFFLINE_STEPS];unsigned count=0;cJSON *actions=cJSON_Parse(json);
    bool supported=offline_plan(&config,actions,steps,&count);cJSON_Delete(actions);
    if(!supported){last_result="unsupported";goto done;}
    executed_steps=0;
    for(unsigned i=0;i<count;++i){
        if(esp_timer_get_time()-started>6000000){last_result="preflight_timeout";goto fail;}
        offline_step_t *s=&steps[i];offline_device_t *d=&config.devices[s->device];prepared_t *p=&prepared[i];memset(p,0,sizeof(*p));
        p->before[p->count++]=(luma_miio_prop_value_t){d->siid,d->power_pi,LUMA_MIIO_VALUE_BOOL,0};
        if(s->brightness)p->before[p->count++]=(luma_miio_prop_value_t){d->siid,d->brightness_pi,LUMA_MIIO_VALUE_INT,0};
        if(s->kelvin)p->before[p->count++]=(luma_miio_prop_value_t){d->siid,d->temperature_pi,LUMA_MIIO_VALUE_INT,0};
        int fd=connect_device(d);bool ok=fd>=0&&hello(fd,d->did,&p->stamp)&&request(fd,d,p->stamp,1+(esp_random()%0x7ffffff0u),p->before,p->count,false);
        if(fd>=0)close(fd);
        if(!ok&&rediscover(d)){
            fd=connect_device(d);ok=fd>=0&&hello(fd,d->did,&p->stamp)&&request(fd,d,p->stamp,1+(esp_random()%0x7ffffff0u),p->before,p->count,false);if(fd>=0)close(fd);
        }
        if(!ok){last_result="preflight_unreachable";goto fail;}
        memcpy(p->desired,p->before,sizeof(p->before));unsigned j=0;
        if(s->power!=-1)p->desired[j].value=s->power==2?!p->before[j].value:s->power;
        ++j;
        if(s->brightness)p->desired[j++].value=s->brightness;
        if(s->kelvin)p->desired[j].value=s->kelvin;
    }
    if(read_only){last_result="probe_confirmed";result=OFFLINE_CONFIRMED;goto done;}
    /* Everything was authenticated before the first write. Once writes begin,
     * any failure is uncertain and must not trigger a whole-scene cloud replay. */
    for(unsigned i=0;i<count;++i){
        prepared_t *p=&prepared[i];offline_device_t *d=&config.devices[steps[i].device];
        bool different=false;for(unsigned k=0;k<p->count;++k)different|=p->before[k].value!=p->desired[k].value;
        if(different){
            confirm_context_t c={.device=d,.prepared=p,.fd=connect_device(d),
                                 .id=1+(esp_random()%0x7ffffff0u)};
            if(c.fd<0){last_result="partial_or_unconfirmed";result=OFFLINE_UNCERTAIN;goto uncertain_out;}
            static const air_offline_confirm_ops_t ops={write_once,readback_matches,wait_for_readback};
            bool ok=air_offline_apply_and_confirm(&ops,&c);
            if(c.fd>=0)close(c.fd);
            if(!ok){last_result="partial_or_unconfirmed";result=OFFLINE_UNCERTAIN;goto uncertain_out;}
        }
        ++executed_steps;
    }
    ++confirmed;last_result="confirmed";result=OFFLINE_CONFIRMED;goto done;
fail:++preflight_failed;goto done;
uncertain_out:++uncertain;
done:last_duration_ms=(uint32_t)((esp_timer_get_time()-started)/1000);memset(prepared,0,sizeof(prepared));xSemaphoreGive(io);return result;
}
cJSON *air_offline_status(void)
{
    cJSON *j=cJSON_CreateObject();if(!j)return NULL;
    bool locked=io&&xSemaphoreTake(io,pdMS_TO_TICKS(5))==pdTRUE;
    cJSON_AddBoolToObject(j,"ready",air_offline_ready());cJSON_AddBoolToObject(j,"busy",!locked);
    if(locked){
        cJSON_AddStringToObject(j,"revision",config.revision);
        cJSON_AddNumberToObject(j,"devices",config.device_count);cJSON_AddNumberToObject(j,"scenes",config.scene_count);
        cJSON_AddStringToObject(j,"last_result",last_result);cJSON_AddNumberToObject(j,"last_duration_ms",last_duration_ms);
        cJSON_AddNumberToObject(j,"confirmed",confirmed);cJSON_AddNumberToObject(j,"uncertain",uncertain);
        cJSON_AddNumberToObject(j,"preflight_failed",preflight_failed);cJSON_AddNumberToObject(j,"executed_steps",executed_steps);
        xSemaphoreGive(io);
    }
    return j;
}
