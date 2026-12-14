/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/container.h"
#include <string.h>
static uint32_t u32(const unsigned char* p) { return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static uint64_t u64(const unsigned char* p) { return u32(p)|((uint64_t)u32(p+4)<<32); }
int waka_container_validate(const void* data,size_t size,const WakaContainerPolicy* policy,WakaContainerView* view)
{
    if(view){view->code=NULL;view->code_size=0;}
    if(!data||!policy||!view||size<16)return 1;
    const unsigned char* b=data;
    if(memcmp(b,"SAGEWAK1",8)||u32(b+8)!=1)return 2;
    uint32_t count=u32(b+12);if(count<5||count>8||size<16+24*count)return 1;
    static const char* tags[]={"HEAD","CODE","SCHM","META","EFFX","DBUG","DEPS","FNHS"};
    size_t next=16+24*count;unsigned seen=0,previous=0;uint32_t flags=0,target=0;
    WakaContainerView result={0};
    for(uint32_t i=0;i<count;++i){
        const unsigned char* entry=b+16+24*i;unsigned tag=0;
        while(tag<8&&memcmp(entry,tags[tag],4))++tag;
        if(tag==8||u32(entry+4)||(seen&(1u<<tag))||(i&&tag<=previous))return 1;
        uint64_t offset=u64(entry+8),length=u64(entry+16);
        if(offset!=next||offset>size||length>size-(size_t)offset)return 1;
        next+=(size_t)length;seen|=1u<<tag;previous=tag;
        const unsigned char* payload=b+(size_t)offset;
        if(tag==0){
            if(length!=104)return 1;
            uint32_t abi=u32(payload),minimum=u32(payload+4),maximum=u32(payload+8);
            target=u32(payload+12);flags=u32(payload+84);
            if(abi!=policy->abi_version||minimum!=3||maximum!=14||target!=14||u32(payload+16)!=1||
               policy->bytecode_min>policy->bytecode_max||target<policy->bytecode_min||target>policy->bytecode_max)return 2;
            if(flags&~7u)return 2;
        }else if(tag==1){
            if(!length||payload[0]!=target)return 2;
            result.code=payload;result.code_size=(size_t)length;
        }else if(tag==4||tag==6){
            const unsigned char* expected=tag==4?policy->effects_sha256:policy->dependencies_sha256;
            if(!length)return 1;
            if(expected){unsigned char actual[32];waka_sha256(payload,(size_t)length,actual);if(memcmp(actual,expected,32))return 3;}
            else if(length!=2||memcmp(payload,"[]",2))return 3;
        }else if(tag==5){
            /* W8.2: DBUG carries versioned source-map metadata; reject mismatched versions. */
            if(length<13||memcmp(payload,"{\"version\":1,",13)!=0)return 2;
        }
    }
    if(next!=size||(seen&0x57u)!=0x57u)return 1;
    if(((flags&1u)!=0)==((seen&(1u<<3))!=0)||((flags&2u)!=0)==((seen&(1u<<5))!=0))return 1;
    *view=result;return 0;
}
