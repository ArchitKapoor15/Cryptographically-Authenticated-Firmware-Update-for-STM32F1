#include <libopencm3/stm32/memorymap.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/rcc.h>
#include <libopencm3/cm3/vector.h>
#include <libopencm3/cm3/scb.h>

#include <string.h>

#include "aes.h"
#include "core/uart.h"
#include "core/system.h"
#include "comms.h"
#include "core/crc.h"
#include "bl-flash.h"
#include "core/simple-timer.h"
#include "core/fw-info.h"
#include "ascon/api.h"
#include "ascon/ascon.h"
#include "ascon/permutations.h"
#include "ascon/word.h"

#define UART_PORT GPIOA
#define TX_PIN GPIO9
#define RX_PIN GPIO10

#define SYNC_SEQ_0 (0xC4)
#define SYNC_SEQ_1 (0x55)
#define SYNC_SEQ_2 (0x7E)
#define SYNC_SEQ_3 (0x10)

#define DEFAULT_TIMEOUT (5000)

typedef enum bl_state_t{
    State_Sync,
    State_WaitForUpdateReq,
    State_DeviceIDReq,
    State_DeviceIDRes,
    State_FWLenReq,
    State_FWLenRes,
    State_EraseApp,
    State_ReceiveFW,
    State_Done,
}bl_state_t;

static const uint8_t secret_key[16] = {
    0x00,0x01,0x02,0x03,
    0x04,0x05,0x06,0x07,
    0x08,0x09,0x0a,0x0b,
    0x0c,0x0d,0x0e,0x0f,
};

static bl_state_t state = State_Sync;
static uint32_t fw_len = 0;
static uint32_t bytes_written = 0;
static uint8_t sync_seq[4] = {0};
static timer_t timer;
static packet_t packet;

static firmware_info_t* firmware_info = (firmware_info_t*)FW_INFO_START_ADD;

static void gpio_setup(void){
    rcc_periph_clock_enable(RCC_GPIOA);
    gpio_set_mode(UART_PORT,GPIO_MODE_OUTPUT_2_MHZ,GPIO_CNF_OUTPUT_ALTFN_PUSHPULL,TX_PIN);
    gpio_set_mode(UART_PORT,GPIO_MODE_INPUT,GPIO_CNF_INPUT_FLOAT,RX_PIN);
}

static void gpio_teardown(void){
    gpio_set_mode(UART_PORT,GPIO_MODE_INPUT,GPIO_CNF_INPUT_FLOAT,TX_PIN);
    gpio_set_mode(UART_PORT,GPIO_MODE_INPUT,GPIO_CNF_INPUT_FLOAT,RX_PIN);
    rcc_periph_clock_disable(RCC_GPIOA);
}

static void jump_to_main(void){
    vector_table_t* main_vector_table = (vector_table_t*)MAIN_APP_START_ADD;
    main_vector_table->reset();
}

static void aes_cbc_mac_step(AES_Block_t aes_state,AES_Block_t prev_state,const AES_Block_t* key_schedule){
    for(uint8_t i=0 ; i<AES_BLOCK_SIZE; i++){
        ((uint8_t*)aes_state)[i] ^= ((uint8_t*)prev_state)[i];
    }

    AES_EncryptBlock(aes_state,key_schedule);
    memcpy(prev_state,aes_state,AES_BLOCK_SIZE);
}

static bool validate_fw_img(void){
    const uint8_t* signature = (const uint8_t*)SIGNATURE_ADDRESS;

    if(firmware_info->sentinel != FW_INFO_SENTINEL) return false;
    if(firmware_info->device_id != DEVICE_ID) return false;
    
    AES_Block_t Round_keys[NUM_ROUND_KEYS_128];
    AES_KeySchedule128(secret_key,Round_keys);

    AES_Block_t aes_state = {0};
    AES_Block_t prev_state = {0};

    uint8_t bytes_t_pad = 16 - (firmware_info->length % 16);
    if(!bytes_t_pad){
        bytes_t_pad = 16;
    }

    memcpy(aes_state,firmware_info,AES_BLOCK_SIZE);
    aes_cbc_mac_step(aes_state,prev_state,Round_keys);

    uint32_t offset=0;
    while(offset < firmware_info->length){
        if(offset == FW_INFO_START_ADD - MAIN_APP_START_ADD){
            offset += 2*AES_BLOCK_SIZE;
            continue;
        }

        if(firmware_info->length - offset > AES_BLOCK_SIZE){
            memcpy(aes_state,(void*)MAIN_APP_START_ADD + offset,AES_BLOCK_SIZE);
            aes_cbc_mac_step(aes_state,prev_state,Round_keys);
        }else{
            if(bytes_t_pad == 16){
                memcpy(aes_state,(void*)MAIN_APP_START_ADD + offset,AES_BLOCK_SIZE);
                aes_cbc_mac_step(aes_state,prev_state,Round_keys);

                memset(aes_state,bytes_t_pad,AES_BLOCK_SIZE);
                aes_cbc_mac_step(aes_state,prev_state,Round_keys);
            }else{
                memcpy(aes_state,(void*)MAIN_APP_START_ADD+offset,AES_BLOCK_SIZE-bytes_t_pad);
                memset((void*)(aes_state)+(AES_BLOCK_SIZE-bytes_t_pad),bytes_t_pad,bytes_t_pad);
                aes_cbc_mac_step(aes_state,prev_state,Round_keys);
            }
        }
        offset += AES_BLOCK_SIZE;
    }

    return !memcmp(signature,aes_state,AES_BLOCK_SIZE);
}

typedef struct{
    ascon_state_t state;
    uint8_t word[8];
    uint8_t word_length;
    uint8_t word_index;
}ascon_mac_stream_t;

static void ascon_mac_stream_absorb_word(ascon_mac_stream_t* ctx){
    ctx->state.x[ctx->word_index] ^= LOADBYTES(ctx->word,8);
    ctx->word_length = 0;

    ctx->word_index++;
    if(ctx->word_index == 4){
        ctx->word_index = 0;
        P12(&ctx->state);
    }
}

static void ascon_mac_stream_init(ascon_mac_stream_t* ctx,const uint8_t* key){
    ctx->state.x[0] = ASCON_MAC_IV;
    ctx->state.x[1] = LOADBYTES(key,8);
    ctx->state.x[2] = LOADBYTES(key+8,8);
    ctx->state.x[3] = 0;
    ctx->state.x[4] = 0;
    ctx->word_length = 0;
    ctx->word_index = 0;
    P12(&ctx->state);
}

static void ascon_mac_stream_update(ascon_mac_stream_t* ctx,
                                    const uint8_t* data,uint32_t length){
    while(length > 0){
        ctx->word[ctx->word_length++] = *data++;
        length--;
        if(ctx->word_length == 8){
            ascon_mac_stream_absorb_word(ctx);
        }
    }
}

static void ascon_mac_stream_final(ascon_mac_stream_t* ctx,
                                   uint8_t tag[CRYPTO_BYTES]){
    ctx->state.x[ctx->word_index] ^= LOADBYTES(ctx->word,ctx->word_length);
    ctx->state.x[ctx->word_index] ^= PAD(ctx->word_length);
    ctx->state.x[4] ^= DSEP();
    P12(&ctx->state);

    STOREBYTES(tag,ctx->state.x[0],8);
    STOREBYTES(tag+8,ctx->state.x[1],8);
}

static bool validate_fw_img_ascon(void){
    const uint8_t* application = (const uint8_t*)MAIN_APP_START_ADD;
    const uint8_t* signature = (const uint8_t*)SIGNATURE_ADDRESS;
    const uint32_t signature_offset = SIGNATURE_ADDRESS - MAIN_APP_START_ADD;
    ascon_mac_stream_t mac;
    uint8_t calculated_tag[CRYPTO_BYTES];
    uint8_t difference = 0;

    if(firmware_info->sentinel != FW_INFO_SENTINEL) return false;
    if(firmware_info->device_id != DEVICE_ID) return false;
    if(firmware_info->length < signature_offset + CRYPTO_BYTES) return false;
    if(firmware_info->length > MAX_FLASH_APP_SIZE) return false;

    ascon_mac_stream_init(&mac,secret_key);
    ascon_mac_stream_update(&mac,application,signature_offset);
    ascon_mac_stream_update(
        &mac,
        application + signature_offset + CRYPTO_BYTES,
        firmware_info->length - signature_offset - CRYPTO_BYTES
    );
    ascon_mac_stream_final(&mac,calculated_tag);

    for(uint8_t i = 0; i < CRYPTO_BYTES; i++){
        difference |= calculated_tag[i] ^ signature[i];
    }
    return difference == 0;
}

static void bootloading_failed(void){
    create_sb_pkt(&packet,BL_NACK);
    comms_send(&packet);
    state = State_Done;
}

static void check_for_timeout(void){
    if(simple_timer_has_elapsed(&timer)){
        bootloading_failed();
    }
}

static bool is_device_id_pkt(const packet_t* pkt){
    if(pkt->length != 2){
        return false;
    }

    if(pkt->data[0] != BL_DEV_ID_RES){
        return false;
    }

    for(uint8_t i=2; i<PACKET_DATA_LENGTH; i++){
        if(pkt->data[i] != 0xFF){
            return false;
        }
    }

    return true;
}

static bool is_fw_len_pkt(const packet_t* pkt){
    if(pkt->length != 5){
        return false;
    }

    if(pkt->data[0] != BL_FW_LEN_RES){
        return false;
    }

    for(uint8_t i=5; i<PACKET_DATA_LENGTH; i++){
        if(pkt->data[i] != 0xFF){
            return false;
        }
    }
    
    return true;
}

int main(void){
    system_setup();
    uart_setup();
    gpio_setup();
    comms_setup();

    simple_timer_setup(&timer,DEFAULT_TIMEOUT,false);

    while(state != State_Done){
        if(state == State_Sync){
            if(uart_data_available()){
                sync_seq[0] = sync_seq[1];
                sync_seq[1] = sync_seq[2];
                sync_seq[2] = sync_seq[3];
                sync_seq[3] = uart_read_byte();

                bool is_match = sync_seq[0] == SYNC_SEQ_0;
                is_match = is_match && (sync_seq[1] == SYNC_SEQ_1);
                is_match = is_match && (sync_seq[2] == SYNC_SEQ_2);
                is_match = is_match && (sync_seq[3] == SYNC_SEQ_3);

                if(is_match){
                    create_sb_pkt(&packet,BL_SYNC_OBS);
                    comms_send(&packet);
                    simple_timer_reset(&timer);
                    state = State_WaitForUpdateReq;
                }else{
                    check_for_timeout();
                }
            }else{
                check_for_timeout();
            }
            continue;
        }

        comms_update();

        switch(state){
            case State_WaitForUpdateReq : {
                if(comms_pkt_available()){
                    comms_read(&packet);
                    if(is_sb_pkt(&packet,BL_FW_UPD_REQ)){
                        simple_timer_reset(&timer);
                        create_sb_pkt(&packet,BL_FW_UPD_RES);
                        comms_send(&packet);
                        state = State_DeviceIDReq;
                    }else{
                        bootloading_failed();
                    }
                }else{
                    check_for_timeout();
                }
            } break;

            case State_DeviceIDReq : {
                simple_timer_reset(&timer);
                create_sb_pkt(&packet,BL_DEV_ID_REQ);
                comms_send(&packet);
                state = State_DeviceIDRes;
            } break;

            case State_DeviceIDRes : {
                if(comms_pkt_available()){
                    comms_read(&packet);
                    if(is_device_id_pkt(&packet) && (packet.data[1] == DEVICE_ID)){
                        simple_timer_reset(&timer);
                        state = State_FWLenReq;
                    }else{
                        bootloading_failed();
                    }
                }else{
                    check_for_timeout();
                }
            } break;

            case State_FWLenReq : {
                simple_timer_reset(&timer);
                create_sb_pkt(&packet,BL_FW_LEN_REQ);
                comms_send(&packet);
                state = State_FWLenRes;
            } break;

            case State_FWLenRes : {
                if(comms_pkt_available()){
                    comms_read(&packet);

                    fw_len = (
                        (packet.data[1])       |
                        (packet.data[2] << 8)  |
                        (packet.data[3] << 16) |
                        (packet.data[4] << 24)
                    );

                    if(is_fw_len_pkt(&packet) && (fw_len <= MAX_FLASH_APP_SIZE)){
                        state = State_EraseApp;
                    }else{
                        bootloading_failed();
                    }
                }else{
                    check_for_timeout();
                }
            } break;

            case State_EraseApp : {
                bl_flash_erase_app();
                create_sb_pkt(&packet,BL_READY_FOR_DATA);
                comms_send(&packet);
                simple_timer_reset(&timer);
                state = State_ReceiveFW;
            } break;

            case State_ReceiveFW : {
                if(comms_pkt_available()){
                    comms_read(&packet);
                    const uint8_t pkt_len = (packet.length & 0x0F)+1;
                    bl_flash_write(MAIN_APP_START_ADD+bytes_written,packet.data,pkt_len);
                    bytes_written += pkt_len;
                    simple_timer_reset(&timer);
                    if(bytes_written >= fw_len){
                        create_sb_pkt(&packet,BL_FW_UPDATE_SUCCESSFUL);
                        comms_send(&packet);
                        state = State_Done;
                    }else{
                        create_sb_pkt(&packet,BL_READY_FOR_DATA);
                        comms_send(&packet);
                    }
                }else{
                    check_for_timeout();
                }
            } break;
            
            default : {
                state = State_Sync;
            }
        }
    }

    system_delay(150);
    gpio_teardown();
    uart_teardown();
    system_teardown();

    // AES-CBC-MAC
    // 
    // if(validate_fw_img()){
    //     jump_to_main();
    // }else{
    //     scb_reset_core();
    // }
    //
    // OR
    // 
    // ASCON-MAC
    // 
    if(validate_fw_img_ascon()){
        jump_to_main();
    }else{
        scb_reset_core();
    }

    return 0;
}