#include "air_offline_plan.h"
#include <ctype.h>
#include <string.h>

static bool text(const cJSON *o, const char *k, char *out, unsigned cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o,k);
    if (!cJSON_IsString(v) || !v->valuestring || strlen(v->valuestring)>=cap) return false;
    strcpy(out,v->valuestring); return true;
}
static bool integer(const cJSON *o, const char *k, int low, double high, uint32_t *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o,k);
    if (!cJSON_IsNumber(v) || v->valuedouble<low || v->valuedouble>high) return false;
    *out = (uint32_t)v->valuedouble; return v->valuedouble==(double)*out;
}
static bool entity(const char *s, const char *prefix)
{
    size_t n = strlen(prefix);
    if (strncmp(s,prefix,n) || !s[n]) return false;
    for (s+=n; *s; ++s) if (!(*s>='a'&&*s<='z')&&!(*s>='0'&&*s<='9')&&*s!='_') return false;
    return true;
}
static bool ip_private(const char *s)
{
    unsigned octets[4]={0}, n=0, digits=0;
    for (;*s;++s) {
        if (*s=='.') { if (!digits || n>=3) return false; ++n; digits=0; }
        else if (*s>='0'&&*s<='9') { if (++digits>3) return false; octets[n]=octets[n]*10+(*s-'0'); if(octets[n]>255)return false; }
        else return false;
    }
    return n==3&&digits&&octets[3]>0&&octets[3]<255&&
        (octets[0]==10||(octets[0]==192&&octets[1]==168)||(octets[0]==172&&octets[1]>=16&&octets[1]<=31));
}
static int hex(char c) { if(c>='0'&&c<='9')return c-'0'; if(c>='a'&&c<='f')return c-'a'+10; if(c>='A'&&c<='F')return c-'A'+10; return -1; }
static bool step_valid(const offline_config_t *c,const offline_step_t *s)
{
    if(s->device>=c->device_count||s->power < -1||s->power>2||s->brightness>100)return false;
    const offline_device_t *d=&c->devices[s->device];
    return (s->power!=-1||s->brightness||s->kelvin)&&(!s->brightness||d->brightness_pi)&&
        (!s->kelvin||(d->temperature_pi&&s->kelvin>=d->temperature_min&&s->kelvin<=d->temperature_max));
}
bool offline_config_parse(const cJSON *doc,offline_config_t *out)
{
    if(!cJSON_IsObject(doc)||!out)return false;
    memset(out,0,sizeof(*out)); uint32_t value;
    if(!integer(doc,"schema",1,1,&value)||!text(doc,"revision",out->revision,sizeof(out->revision))||strlen(out->revision)!=32)return false;
    for(unsigned i=0;i<32;++i)if(hex(out->revision[i])<0)return false;
    const cJSON *devices=cJSON_GetObjectItemCaseSensitive(doc,"devices"), *scenes=cJSON_GetObjectItemCaseSensitive(doc,"scenes");
    if(!cJSON_IsArray(devices)||!cJSON_IsArray(scenes)||cJSON_GetArraySize(devices)<1||cJSON_GetArraySize(devices)>OFFLINE_DEVICES||cJSON_GetArraySize(scenes)>OFFLINE_SCENES)return false;
    out->device_count=(uint8_t)cJSON_GetArraySize(devices);out->scene_count=(uint8_t)cJSON_GetArraySize(scenes);
    for(unsigned i=0;i<out->device_count;++i){
        const cJSON *row=cJSON_GetArrayItem(devices,i);offline_device_t *d=&out->devices[i];char token[33];
        if(!text(row,"entity",d->entity,sizeof(d->entity))||(!entity(d->entity,"light.")&&!entity(d->entity,"switch."))||
           !text(row,"alias",d->alias,sizeof(d->alias))||(d->alias[0]&&!entity(d->alias,"light.")&&!entity(d->alias,"switch."))||
           !text(row,"ip",d->ip,sizeof(d->ip))||!ip_private(d->ip)||!integer(row,"did",1,4294967294.0,&d->did)||
           !text(row,"token",token,sizeof(token))||strlen(token)!=32)return false;
        for(unsigned j=0;j<16;++j){int a=hex(token[2*j]),b=hex(token[2*j+1]);if(a<0||b<0)return false;d->token[j]=(uint8_t)(a*16+b);}memset(token,0,sizeof(token));
        if(!integer(row,"siid",1,255,&value))return false;
        d->siid=(uint8_t)value;
        if(!integer(row,"power_pi",1,255,&value))return false;
        d->power_pi=(uint8_t)value;
        if(!integer(row,"brightness_pi",0,255,&value))return false;
        d->brightness_pi=(uint8_t)value;
        if(!integer(row,"temperature_pi",0,255,&value))return false;
        d->temperature_pi=(uint8_t)value;
        if(!integer(row,"temperature_min",0,10000,&value))return false;
        d->temperature_min=(uint16_t)value;
        if(!integer(row,"temperature_max",0,10000,&value)||value<d->temperature_min)return false;
        d->temperature_max=(uint16_t)value;
        for(unsigned j=0;j<i;++j){const offline_device_t *p=&out->devices[j];if(p->did==d->did||!strcmp(p->entity,d->entity)||
            (d->alias[0]&&(!strcmp(p->entity,d->alias)||!strcmp(p->alias,d->alias)))||(p->alias[0]&&!strcmp(p->alias,d->entity)))return false;}
    }
    for(unsigned i=0;i<out->scene_count;++i){
        const cJSON *row=cJSON_GetArrayItem(scenes,i);offline_scene_t *s=&out->scenes[i];
        if(!text(row,"entity",s->entity,sizeof(s->entity))||!entity(s->entity,"scene."))return false;
        for(unsigned j=0;j<i;++j)if(!strcmp(s->entity,out->scenes[j].entity))return false;
        const cJSON *steps=cJSON_GetObjectItemCaseSensitive(row,"steps");
        if(!cJSON_IsArray(steps)||cJSON_GetArraySize(steps)<1||cJSON_GetArraySize(steps)>OFFLINE_DEVICES)return false;
        s->count=(uint8_t)cJSON_GetArraySize(steps);unsigned mask=0;
        for(unsigned j=0;j<s->count;++j){
            const cJSON *r=cJSON_GetArrayItem(steps,j);offline_step_t *st=&s->steps[j];
            if(!integer(r,"device",0,out->device_count-1,&value))return false;
            st->device=(uint8_t)value;
            if(mask&(1u<<st->device))return false;
            mask|=1u<<st->device;
            if(!integer(r,"power",0,1,&value))return false;
            st->power=(int8_t)value;
            if(!integer(r,"brightness",0,100,&value))return false;
            st->brightness=(uint8_t)value;
            if(!integer(r,"kelvin",0,10000,&value))return false;
            st->kelvin=(uint16_t)value;
            if(!step_valid(out,st))return false;
        }
    }
    out->schema=OFFLINE_SCHEMA;return true;
}
bool offline_plan(const offline_config_t *c,const cJSON *actions,offline_step_t out[OFFLINE_STEPS],unsigned *count)
{
    if(!c||c->schema!=OFFLINE_SCHEMA||!cJSON_IsArray(actions)||cJSON_GetArraySize(actions)>6||!out||!count)return false;
    *count=0;unsigned device_mask=0;
    const cJSON *a;
    cJSON_ArrayForEach(a,actions){
        char name[OFFLINE_ENTITY],service[16];
        if(!cJSON_IsObject(a)||cJSON_GetArraySize(a)!=2||!text(a,"entity_id",name,sizeof(name))||!text(a,"service",service,sizeof(service)))return false;
        if(entity(name,"scene.")){
            if(strcmp(service,"turn_on"))return false;
            unsigned i;
            for(i=0;i<c->scene_count;++i)if(!strcmp(name,c->scenes[i].entity))break;
            if(i==c->scene_count||*count+c->scenes[i].count>OFFLINE_STEPS)return false;
            for(unsigned j=0;j<c->scenes[i].count;++j){offline_step_t s=c->scenes[i].steps[j];
                if(device_mask&(1u<<s.device))return false;
                device_mask|=1u<<s.device;out[(*count)++]=s;}
        }else{
            unsigned i;for(i=0;i<c->device_count;++i)if(!strcmp(name,c->devices[i].entity)||(c->devices[i].alias[0]&&!strcmp(name,c->devices[i].alias)))break;
            if(i==c->device_count||*count>=OFFLINE_STEPS||(device_mask&(1u<<i)))return false;
            int power=!strcmp(service,"turn_on")?1:!strcmp(service,"turn_off")?0:!strcmp(service,"toggle")?2:-2;
            if(power<0)return false;
            device_mask|=1u<<i;out[(*count)++]=(offline_step_t){.device=(uint8_t)i,.power=(int8_t)power};
        }
    }
    return true;
}
