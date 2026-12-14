/* MiBeacon v4/v5 format: Bluetooth-Devices/xiaomi-ble and ESPHome xiaomi_ble.
 * Independent bounded implementation; AES block primitive is the project's
 * existing implementation. CCM: 12-byte nonce, 4-byte tag, AAD byte 0x11. */
#include "gateway_mibeacon_core.h"
#include "miio/luma_miio_crypto.h"
#include <string.h>

static uint16_t le16(const uint8_t *p){return (uint16_t)(p[0]|((uint16_t)p[1]<<8));}
bool gateway_mibeacon_gatt_battery(const uint8_t *data, size_t size, uint8_t *percent)
{
    if (!data || !percent || size != 1 || data[0] > 100) return false;
    *percent = data[0];
    return true;
}
bool gateway_mibeacon_gatt_voltage(const uint8_t *data, size_t size, uint16_t *millivolts)
{
    if (!data || !millivolts || size != 5) return false;
    uint16_t value = le16(data + 3);
    if (value < 1800 || value > 3600) return false;
    *millivolts = value;
    return true;
}
static void mac_block(const uint8_t key[16],uint8_t chain[16],const uint8_t block[16])
{
    uint8_t tmp[16];for(unsigned i=0;i<16;++i)tmp[i]=chain[i]^block[i];
    luma_aes128_encrypt_block(key,tmp,chain);memset(tmp,0,sizeof(tmp));
}
static bool ccm(const uint8_t key[16],const uint8_t nonce[12],const uint8_t *cipher,
                size_t size,const uint8_t tag[4],uint8_t *plain)
{
    if(!size||size>48)return false;
    uint8_t counter[16]={2},stream[16],chain[16]={0},block[16]={0x4a};
    memcpy(counter+1,nonce,12);memcpy(block+1,nonce,12);block[15]=(uint8_t)size;
    mac_block(key,chain,block);
    memset(block,0,sizeof(block));block[1]=1;block[2]=0x11;mac_block(key,chain,block);
    for(size_t offset=0;offset<size;offset+=16){
        counter[15]=(uint8_t)(offset/16+1);luma_aes128_encrypt_block(key,counter,stream);
        memset(block,0,sizeof(block));size_t count=size-offset<16?size-offset:16;
        for(size_t i=0;i<count;++i)plain[offset+i]=block[i]=cipher[offset+i]^stream[i];
        mac_block(key,chain,block);
    }
    counter[15]=0;luma_aes128_encrypt_block(key,counter,stream);unsigned mismatch=0;
    for(unsigned i=0;i<4;++i)mismatch|=(unsigned)(tag[i]^chain[i]^stream[i]);
    memset(chain,0,sizeof(chain));memset(stream,0,sizeof(stream));memset(block,0,sizeof(block));
    if(mismatch)memset(plain,0,size);
    return mismatch==0;
}
bool gateway_mibeacon_decode(const uint8_t *f,size_t n,const uint8_t mac[6],const uint8_t key[16],gateway_mibeacon_value_t *out)
{
    if(!f||!mac||!key||!out||n<12||n>64)return false;
    uint16_t control=le16(f);unsigned version=control>>12;
    if((version!=4&&version!=5)||le16(f+2)!=0x055b||!(control&0x0040)||!(control&0x0008))return false;
    size_t offset=5;
    if(control&0x0010){if(n<11||memcmp(f+5,mac,6))return false;offset+=6;}
    if(control&0x0020){if(offset>=n)return false;uint8_t capabilities=f[offset++];if(capabilities&0x20)++offset;}
    if(offset+7>=n||n-offset-7>48)return false;
    uint8_t nonce[12],plain[48];memcpy(nonce,mac,6);memcpy(nonce+6,f+2,3);memcpy(nonce+9,f+n-7,3);
    if(!ccm(key,nonce,f+offset,n-offset-7,f+n-4,plain))return false;
    memset(out,0,sizeof(*out));out->counter=(uint32_t)f[4]|((uint32_t)f[n-7]<<8)|((uint32_t)f[n-6]<<16)|((uint32_t)f[n-5]<<24);
    size_t length=n-offset-7;
    for(size_t i=0;i<length;){
        if(i+3>length)return false;
        uint16_t type=le16(plain+i);uint8_t size=plain[i+2];i+=3;
        if(i+size>length)return false;
        const uint8_t *p=plain+i;
        if(type==0x1004&&size==2){out->temperature=(int16_t)le16(p);out->temperature_valid=true;}
        else if(type==0x1006&&size==2){out->humidity=le16(p);out->humidity_valid=true;}
        else if(type==0x100d&&size==4){out->temperature=(int16_t)le16(p);out->humidity=le16(p+2);out->temperature_valid=out->humidity_valid=true;}
        else if((type==0x100a||type==0x4803)&&size==1){out->battery=p[0];out->battery_valid=true;}
        i+=size;
    }
    memset(plain,0,sizeof(plain));
    return (out->temperature_valid||out->humidity_valid||out->battery_valid)&&
        (!out->temperature_valid||(out->temperature>=-400&&out->temperature<=850))&&
        (!out->humidity_valid||out->humidity<=1000)&&(!out->battery_valid||out->battery<=100);
}
