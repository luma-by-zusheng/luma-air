#include "gateway_mibeacon.h"
#include "gateway_mibeacon_core.h"
#include "gateway_manager.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SENSOR_COUNT 4
#define GATT_INITIAL_DELAY_MS 15000ULL
#define GATT_RETRY_MS 600000ULL
#define GATT_INTERVAL_MS 43200000ULL
#define BATTERY_TTL_S 172800
typedef struct {uint32_t schema;uint8_t mac[6],key[16];char name[40];} sensor_config_t;
typedef struct {
    sensor_config_t config;
    gateway_mibeacon_value_t values;
    uint64_t sample_ms[4], seen_ms, authenticated_ms, next_gatt_ms;
    uint32_t counter, received, errors, update_seq, battery_epoch, voltage_epoch;
    uint32_t field_seq[2], published_seq[2];
    uint16_t millivolts;
    int rssi, gatt_error;
    uint8_t published_availability[2], gatt_failures, address_type;
    bool seen_counter, dirty, discovery, voltage_valid, battery_gatt, gatt_pending, address_known;
} sensor_t;
/* Separate NVS keys preserve sensor configuration while retaining the last
 * timestamped battery sample. They never contain the bind key. */
typedef struct {
    uint32_t schema;
    uint8_t mac[6], flags, battery;
    uint16_t millivolts;
    uint8_t battery_gatt, reserved;
    uint32_t battery_epoch, voltage_epoch;
} battery_cache_t;
typedef struct {uint8_t mac[6],frame[64],size,address_type;int rssi;} packet_t;
static sensor_t *sensors;
static SemaphoreHandle_t lock;
static QueueHandle_t queue;
static uint64_t last_publish;
static uint32_t dropped;
static uint32_t wall_now(void)
{
    time_t now = time(NULL);
    return now >= 1600000000 && (uint64_t)now <= UINT32_MAX ? (uint32_t)now : 0;
}
static double sample_age(const sensor_t *s, unsigned index, uint64_t now)
{
    if (s->sample_ms[index]) return (double)(now-s->sample_ms[index])/1000;
    uint32_t epoch = index == 2 ? s->battery_epoch : index == 3 ? s->voltage_epoch : 0;
    uint32_t wall = wall_now();
    return epoch && wall >= epoch ? (double)(wall-epoch) : -1;
}
static void save_battery(unsigned index, const sensor_t *s)
{
    battery_cache_t cache = {.schema=1, .battery=s->values.battery, .millivolts=s->millivolts,
        .battery_gatt=s->battery_gatt, .battery_epoch=s->battery_epoch, .voltage_epoch=s->voltage_epoch};
    memcpy(cache.mac, s->config.mac, sizeof(cache.mac));
    if (s->values.battery_valid && s->battery_epoch) cache.flags |= 1;
    if (s->voltage_valid && s->voltage_epoch) cache.flags |= 2;
    if (!cache.flags) return;
    nvs_handle_t nvs;
    if (nvs_open("mibeacon", NVS_READWRITE, &nvs) != ESP_OK) return;
    char key[8]; snprintf(key, sizeof(key), "b%u", index);
    if (nvs_set_blob(nvs, key, &cache, sizeof(cache)) == ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}
static void mac_text(const uint8_t mac[6],char text[13]){for(unsigned i=0;i<6;++i)snprintf(text+2*i,3,"%02x",mac[5-i]);}
static int digit(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;}
static bool unhex(const char *s,uint8_t *out,unsigned bytes){if(!s||strlen(s)!=bytes*2)return false;for(unsigned i=0;i<bytes;++i){int a=digit(s[i*2]),b=digit(s[i*2+1]);if(a<0||b<0)return false;out[i]=(uint8_t)(a*16+b);}return true;}
static void worker(void *unused)
{
    (void)unused;packet_t packet;
    for(;;){
        if(xQueueReceive(queue,&packet,portMAX_DELAY)!=pdTRUE)continue;
        xSemaphoreTake(lock,portMAX_DELAY);
        for(unsigned i=0;i<SENSOR_COUNT;++i){sensor_t *s=&sensors[i];if(s->config.schema!=1||memcmp(s->config.mac,packet.mac,6))continue;
            uint64_t now=(uint64_t)esp_timer_get_time()/1000;s->seen_ms=now;s->rssi=packet.rssi;
            gateway_mibeacon_value_t value;
            if(!gateway_mibeacon_decode(packet.frame,packet.size,packet.mac,s->config.key,&value)){++s->errors;break;}
            s->authenticated_ms=now;s->address_type=packet.address_type;s->address_known=true;
            if(s->seen_counter&&s->counter==value.counter)break;
            s->seen_counter=true;s->counter=value.counter;++s->received;
            if(value.temperature_valid){s->values.temperature=value.temperature;s->values.temperature_valid=true;s->sample_ms[0]=now;}
            if(value.humidity_valid){s->values.humidity=value.humidity;s->values.humidity_valid=true;s->sample_ms[1]=now;}
            if(value.battery_valid){s->values.battery=value.battery;s->values.battery_valid=true;s->sample_ms[2]=now;
                s->battery_epoch=wall_now();s->battery_gatt=false;++s->field_seq[0];save_battery(i,s);}
            ++s->update_seq;s->dirty=true;break;
        }
        xSemaphoreGive(lock);
    }
}
void gateway_mibeacon_poll_tick(void)
{
    if(!lock||xSemaphoreTake(lock,0)!=pdTRUE)return;
    uint64_t now=(uint64_t)esp_timer_get_time()/1000;
    for(unsigned i=0;i<SENSOR_COUNT;++i){sensor_t *s=&sensors[i];
        if(s->config.schema!=1||!s->address_known||!s->authenticated_ms||
           now-s->authenticated_ms>180000||now<GATT_INITIAL_DELAY_MS||
           now<s->next_gatt_ms||s->gatt_pending)continue;
        ble_addr_t address={.type=s->address_type};memcpy(address.val,s->config.mac,6);
        if(gateway_manager_poll_sensor(&address)){s->gatt_pending=true;s->next_gatt_ms=now+GATT_RETRY_MS;}
        break;
    }
    xSemaphoreGive(lock);
}
esp_err_t gateway_mibeacon_init(void)
{
    sensors=calloc(SENSOR_COUNT,sizeof(sensor_t));lock=xSemaphoreCreateMutex();queue=xQueueCreate(6,sizeof(packet_t));if(!sensors||!lock||!queue)return ESP_ERR_NO_MEM;
    nvs_handle_t nvs;if(nvs_open("mibeacon",NVS_READONLY,&nvs)==ESP_OK){
        for(unsigned i=0;i<SENSOR_COUNT;++i){char key[8];snprintf(key,sizeof(key),"s%u",i);size_t n=sizeof(sensor_config_t);
            if(nvs_get_blob(nvs,key,&sensors[i].config,&n)!=ESP_OK||n!=sizeof(sensor_config_t)||sensors[i].config.schema!=1)memset(&sensors[i],0,sizeof(sensors[i]));
            if(sensors[i].config.schema==1){battery_cache_t cache;size_t size=sizeof(cache);snprintf(key,sizeof(key),"b%u",i);
                if(nvs_get_blob(nvs,key,&cache,&size)==ESP_OK&&size==sizeof(cache)&&cache.schema==1&&
                   !memcmp(cache.mac,sensors[i].config.mac,6)){
                    sensor_t *s=&sensors[i];
                    if((cache.flags&1)&&cache.battery<=100&&cache.battery_epoch>=1600000000U){s->values.battery=cache.battery;s->values.battery_valid=true;s->battery_epoch=cache.battery_epoch;s->battery_gatt=cache.battery_gatt!=0;s->field_seq[0]=1;s->dirty=true;}
                    if((cache.flags&2)&&cache.millivolts>=1800&&cache.millivolts<=3600&&cache.voltage_epoch>=1600000000U){s->millivolts=cache.millivolts;s->voltage_valid=true;s->voltage_epoch=cache.voltage_epoch;s->field_seq[1]=1;s->dirty=true;}
                }
            }
        }nvs_close(nvs);
    }
    return xTaskCreate(worker,"mibeacon",4096,NULL,2,NULL)==pdPASS?ESP_OK:ESP_ERR_NO_MEM;
}
void gateway_mibeacon_observe(const struct ble_gap_disc_desc *adv)
{
    if(!queue||!lock||xSemaphoreTake(lock,0)!=pdTRUE)return;
    bool enrolled=false;for(unsigned i=0;i<SENSOR_COUNT;++i)enrolled|=sensors[i].config.schema==1&&!memcmp(sensors[i].config.mac,adv->addr.val,6);
    xSemaphoreGive(lock);if(!enrolled)return;
    for(unsigned pos=0;pos<adv->length_data;){unsigned length=adv->data[pos];if(!length||pos+length+1>adv->length_data)break;
        const uint8_t *ad=adv->data+pos+1;
        if(length>=8&&ad[0]==0x16&&ad[1]==0x95&&ad[2]==0xfe&&length-3<=64){packet_t p={.size=(uint8_t)(length-3),.address_type=adv->addr.type,.rssi=adv->rssi};
            memcpy(p.mac,adv->addr.val,6);memcpy(p.frame,ad+3,p.size);if(xQueueSend(queue,&p,0)!=pdTRUE)++dropped;
        }pos+=length+1;
    }
}
void gateway_mibeacon_gatt_result(const uint8_t mac[6], bool battery_valid, uint8_t battery,
                                  bool voltage_valid, uint16_t millivolts, int error)
{
    if(!lock||!mac)return;
    uint64_t now=(uint64_t)esp_timer_get_time()/1000;
    uint32_t epoch=wall_now();
    xSemaphoreTake(lock,portMAX_DELAY);
    for(unsigned i=0;i<SENSOR_COUNT;++i){sensor_t *s=&sensors[i];
        if(s->config.schema!=1||memcmp(s->config.mac,mac,6))continue;
        s->gatt_pending=false;s->gatt_error=error;
        if(battery_valid&&voltage_valid){s->gatt_failures=0;s->next_gatt_ms=now+GATT_INTERVAL_MS;}
        else {++s->gatt_failures;
            if(s->gatt_failures>=40){s->gatt_failures=0;s->next_gatt_ms=now+GATT_RETRY_MS;}
            else s->next_gatt_ms=now+1000+(s->gatt_failures*173U)%500;}
        if(battery_valid&&battery<=100){s->values.battery=battery;s->values.battery_valid=true;
            s->sample_ms[2]=now;s->battery_epoch=epoch;s->battery_gatt=true;++s->field_seq[0];}
        if(voltage_valid&&millivolts>=1800&&millivolts<=3600){s->millivolts=millivolts;s->voltage_valid=true;
            s->sample_ms[3]=now;s->voltage_epoch=epoch;++s->field_seq[1];}
        if(battery_valid||voltage_valid){++s->update_seq;s->dirty=true;save_battery(i,s);}
        break;
    }
    xSemaphoreGive(lock);
}
const char *gateway_mibeacon_configure(const cJSON *j)
{
    const cJSON *mac=cJSON_GetObjectItemCaseSensitive(j,"mac"),*key=cJSON_GetObjectItemCaseSensitive(j,"bindkey"),*name=cJSON_GetObjectItemCaseSensitive(j,"name");
    if(!lock||!cJSON_IsString(mac)||!cJSON_IsString(key)||!cJSON_IsString(name)||strlen(name->valuestring)>=40)return "invalid_sensor";
    sensor_config_t next={.schema=1};uint8_t normal[6];
    if(!unhex(mac->valuestring,normal,6)||!unhex(key->valuestring,next.key,16))return "invalid_sensor_key";
    for(unsigned i=0;i<6;++i)next.mac[i]=normal[5-i];
    strcpy(next.name,name->valuestring);
    xSemaphoreTake(lock,portMAX_DELAY);unsigned slot=SENSOR_COUNT;
    for(unsigned i=0;i<SENSOR_COUNT;++i)if(sensors[i].config.schema==1&&!memcmp(sensors[i].config.mac,next.mac,6)){slot=i;break;}
    if(slot==SENSOR_COUNT)for(unsigned i=0;i<SENSOR_COUNT;++i)if(!sensors[i].config.schema){slot=i;break;}
    const char *error=NULL;
    if(slot==SENSOR_COUNT)error="sensor_limit";
    else {nvs_handle_t nvs;esp_err_t err=nvs_open("mibeacon",NVS_READWRITE,&nvs);
        if(err==ESP_OK){char nkey[8];snprintf(nkey,sizeof(nkey),"s%u",slot);err=nvs_set_blob(nvs,nkey,&next,sizeof(next));if(err==ESP_OK)err=nvs_commit(nvs);nvs_close(nvs);}
        if(err!=ESP_OK)error="nvs_write_failed";else{memset(&sensors[slot],0,sizeof(sensor_t));sensors[slot].config=next;}
    }
    memset(&next,0,sizeof(next));xSemaphoreGive(lock);return error;
}
cJSON *gateway_mibeacon_status(void)
{
    cJSON *j=cJSON_CreateObject(),*rows=cJSON_AddArrayToObject(j,"sensors");if(!lock)return j;
    uint64_t now=(uint64_t)esp_timer_get_time()/1000;xSemaphoreTake(lock,portMAX_DELAY);
    for(unsigned i=0;i<SENSOR_COUNT;++i){const sensor_t *s=&sensors[i];if(s->config.schema!=1)continue;char mac[13];mac_text(s->config.mac,mac);
        cJSON *row=cJSON_CreateObject();cJSON_AddStringToObject(row,"mac",mac);cJSON_AddStringToObject(row,"name",s->config.name);
        cJSON_AddNumberToObject(row,"authenticated_frames",s->received);cJSON_AddNumberToObject(row,"rejected_frames",s->errors);
        cJSON_AddNumberToObject(row,"rssi",s->rssi);cJSON_AddNumberToObject(row,"seen_age_s",s->seen_ms?(double)(now-s->seen_ms)/1000:-1);
        cJSON_AddNumberToObject(row,"authenticated_age_s",s->authenticated_ms?(double)(now-s->authenticated_ms)/1000:-1);
        if(s->values.temperature_valid){cJSON_AddNumberToObject(row,"temperature",s->values.temperature/10.0);cJSON_AddNumberToObject(row,"temperature_age_s",(double)(now-s->sample_ms[0])/1000);}
        if(s->values.humidity_valid){cJSON_AddNumberToObject(row,"humidity",s->values.humidity/10.0);cJSON_AddNumberToObject(row,"humidity_age_s",(double)(now-s->sample_ms[1])/1000);}
        if(s->values.battery_valid){cJSON_AddNumberToObject(row,"battery",s->values.battery);cJSON_AddNumberToObject(row,"battery_age_s",sample_age(s,2,now));
            cJSON_AddStringToObject(row,"battery_source",s->battery_gatt?"gatt":"broadcast");}
        if(s->voltage_valid){cJSON_AddNumberToObject(row,"battery_voltage",s->millivolts/1000.0);cJSON_AddNumberToObject(row,"battery_voltage_age_s",sample_age(s,3,now));}
        cJSON_AddBoolToObject(row,"battery_poll_pending",s->gatt_pending);
        cJSON_AddNumberToObject(row,"battery_poll_error",s->gatt_error);
        cJSON_AddItemToArray(rows,row);
    }
    cJSON_AddNumberToObject(j,"queue_dropped",dropped);xSemaphoreGive(lock);return j;
}
void gateway_mibeacon_publish(const char *gateway_id,bool force,bool (*publish)(const char*,const char*))
{
    if(!lock||!publish)return;
    uint64_t now=(uint64_t)esp_timer_get_time()/1000;
    if(!force&&now-last_publish<10000)return;
    last_publish=now;
    for(unsigned i=0;i<SENSOR_COUNT;++i){sensor_t s;xSemaphoreTake(lock,portMAX_DELAY);s=sensors[i];xSemaphoreGive(lock);if(s.config.schema!=1)continue;
        char mac[13],topic[160],base[96],payload[900],availability[400];mac_text(s.config.mac,mac);snprintf(base,sizeof(base),"luma/gateway/%s/mibeacon/%s",gateway_id,mac);
        const char *fields[]={"temperature","humidity","battery","battery_voltage"},*units[]={"°C","%","%","V"};
        const char *classes[]={"temperature","humidity","battery","voltage"};
        if(force||!s.discovery){bool ok=true;
            for(unsigned f=0;f<4;++f){
                snprintf(topic,sizeof(topic),"homeassistant/sensor/luma_mibeacon_%s_%s/config",mac,fields[f]);
                if(f>=2)snprintf(availability,sizeof(availability),"\"availability\":[{\"topic\":\"luma/gateway/%s/availability\"},{\"topic\":\"%s/%s/availability\"}],\"availability_mode\":\"all\",\"json_attributes_topic\":\"%s/%s/attributes\",",gateway_id,base,fields[f],base,fields[f]);
                else snprintf(availability,sizeof(availability),"\"availability_topic\":\"luma/gateway/%s/availability\",",gateway_id);
                snprintf(payload,sizeof(payload),"{\"name\":\"%s\",\"unique_id\":\"luma_mibeacon_%s_%s\",\"state_topic\":\"%s/%s\",\"unit_of_measurement\":\"%s\",\"device_class\":\"%s\",\"state_class\":\"measurement\",\"expire_after\":%u,%s\"device\":{\"identifiers\":[\"luma_mibeacon_%s\"],\"name\":\"Mijia LYWSD03MMC\",\"manufacturer\":\"Xiaomi\",\"model\":\"LYWSD03MMC\"}}",f==2?"battery (device reported)":fields[f],mac,fields[f],base,fields[f],units[f],classes[f],f>=2?172800u:1800u,availability,mac);
                if(!publish(topic,payload))ok=false;
            }
            xSemaphoreTake(lock,portMAX_DELAY);sensors[i].discovery=ok;xSemaphoreGive(lock);
        }
        /* MQTT retained state must not make an old battery look fresh after a
           restart or reconnect. Track availability from the original sample age. */
        for(unsigned f=2;f<4;++f){unsigned slot=f-2;double age=sample_age(&s,f,now);
            bool valid=f==2?s.values.battery_valid:s.voltage_valid;
            uint8_t desired=valid&&age>=0&&age<=BATTERY_TTL_S?1:2;
            if(force||s.published_availability[slot]!=desired){
                snprintf(topic,sizeof(topic),"%s/%s/availability",base,fields[f]);
                if(publish(topic,desired==1?"online":"offline")){
                    xSemaphoreTake(lock,portMAX_DELAY);
                    if(sensors[i].field_seq[slot]==s.field_seq[slot])sensors[i].published_availability[slot]=desired;
                    xSemaphoreGive(lock);
                }
            }
        }
        if(!s.dirty&&!force)continue;
        bool ok=true;
        for(unsigned f=0;f<4;++f){double age=sample_age(&s,f,now);
            bool valid=f==0?s.values.temperature_valid:f==1?s.values.humidity_valid:f==2?s.values.battery_valid:s.voltage_valid;
            if(!valid||age>(f>=2?BATTERY_TTL_S:1800))continue;
            if(age<0){if(f>=2)ok=false;continue;}
            if(f>=2&&!force&&s.field_seq[f-2]==s.published_seq[f-2])continue;
            if(f>=2){uint32_t epoch=f==2?s.battery_epoch:s.voltage_epoch;
                snprintf(topic,sizeof(topic),"%s/%s/attributes",base,fields[f]);
                if(epoch)snprintf(payload,sizeof(payload),"{\"source\":\"%s\",\"sampled_at_unix\":%lu}",f==2&&!s.battery_gatt?"broadcast":"gatt",(unsigned long)epoch);
                else snprintf(payload,sizeof(payload),"{\"source\":\"%s\",\"sampled_at_unix\":null}",f==2&&!s.battery_gatt?"broadcast":"gatt");
                if(!publish(topic,payload)){ok=false;continue;}
            }
            snprintf(topic,sizeof(topic),"%s/%s",base,fields[f]);
            if(f==0)snprintf(payload,sizeof(payload),"%.1f",s.values.temperature/10.0);
            else if(f==1)snprintf(payload,sizeof(payload),"%.1f",s.values.humidity/10.0);
            else if(f==2)snprintf(payload,sizeof(payload),"%u",s.values.battery);
            else snprintf(payload,sizeof(payload),"%.3f",s.millivolts/1000.0);
            if(!publish(topic,payload))ok=false;
            else if(f>=2){xSemaphoreTake(lock,portMAX_DELAY);
                if(sensors[i].field_seq[f-2]==s.field_seq[f-2])sensors[i].published_seq[f-2]=s.field_seq[f-2];
                xSemaphoreGive(lock);}
        }
        if(ok){xSemaphoreTake(lock,portMAX_DELAY);if(sensors[i].update_seq==s.update_seq)sensors[i].dirty=false;xSemaphoreGive(lock);}
        memset(&s,0,sizeof(s));
    }
}
