#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
"""Run production platform AES/PSA-SHA256 glue against independent system primitives and the protocol vectors."""
from pathlib import Path
import platform, subprocess, tempfile, shlex

root=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='weread-platform-crypto-') as folder:
    path=Path(folder);(path/'aes').mkdir();(path/'psa').mkdir()
    (path/'aes/esp_aes.h').write_text('''
#include <stddef.h>
#include <stdint.h>
#define ESP_AES_DECRYPT 0
typedef struct {unsigned char key[16];} esp_aes_context;
void esp_aes_init(esp_aes_context*);
void esp_aes_free(esp_aes_context*);
int esp_aes_setkey(esp_aes_context*,const unsigned char*,unsigned);
int esp_aes_crypt_cbc(esp_aes_context*,int,size_t,unsigned char*,const unsigned char*,unsigned char*);
''')
    apple=platform.system()=='Darwin'
    (path/'psa/crypto.h').write_text('''
#include <stddef.h>
#include <stdint.h>
typedef int psa_status_t;
typedef uint32_t psa_algorithm_t;
#define PSA_SUCCESS 0
#define PSA_ALG_SHA_256 ((psa_algorithm_t)0x02000009u)
psa_status_t psa_crypto_init(void);
psa_status_t psa_hash_compute(psa_algorithm_t alg, const uint8_t *input, size_t input_length,
                              uint8_t *hash, size_t hash_size, size_t *hash_length);
''')
    common='''
#include "aes/esp_aes.h"
#include "psa/crypto.h"
#include <assert.h>
#include <string.h>
void esp_aes_init(esp_aes_context*c){memset(c,0,sizeof(*c));}
void esp_aes_free(esp_aes_context*c){memset(c,0,sizeof(*c));}
int esp_aes_setkey(esp_aes_context*c,const unsigned char*k,unsigned bits){if(bits!=128)return -1;memcpy(c->key,k,16);return 0;}
psa_status_t psa_crypto_init(void){return PSA_SUCCESS;}
'''
    if apple:
        common+='''
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
int esp_aes_crypt_cbc(esp_aes_context*c,int mode,size_t bytes,unsigned char*iv,const unsigned char*in,unsigned char*out){
 assert(mode==ESP_AES_DECRYPT);size_t used=0;
 int err=CCCrypt(kCCDecrypt,kCCAlgorithmAES128,0,c->key,16,iv,in,bytes,out,bytes,&used);
 if(!err){assert(used==bytes);memcpy(iv,in+bytes-16,16);}return err;
}
psa_status_t psa_hash_compute(psa_algorithm_t alg,const uint8_t *in,size_t len,uint8_t *hash,size_t cap,size_t *out_len){
 assert(alg==PSA_ALG_SHA_256&&cap>=32&&out_len);
 CC_SHA256(in,(CC_LONG)len,hash);*out_len=32;return PSA_SUCCESS;
}
'''
        libs=[]
    else:
        common+='''
#include <openssl/aes.h>
#include <openssl/sha.h>
int esp_aes_crypt_cbc(esp_aes_context*c,int mode,size_t bytes,unsigned char*iv,const unsigned char*in,unsigned char*out){
 assert(mode==ESP_AES_DECRYPT);AES_KEY key;if(AES_set_decrypt_key(c->key,128,&key))return -1;
 AES_cbc_encrypt(in,out,bytes,&key,iv,AES_DECRYPT);return 0;
}
psa_status_t psa_hash_compute(psa_algorithm_t alg,const uint8_t *in,size_t len,uint8_t *hash,size_t cap,size_t *out_len){
 assert(alg==PSA_ALG_SHA_256&&cap>=32&&out_len);
 SHA256(in,len,hash);*out_len=32;return PSA_SUCCESS;
}
'''
        libs=shlex.split(subprocess.check_output(['pkg-config','--cflags','--libs','openssl'],text=True))
    (path/'platform.c').write_text(common)
    subprocess.run(['cc','-std=c11','-D_DEFAULT_SOURCE','-DWEREAD_USE_PLATFORM_CRYPTO','-pthread',
        '-Wall','-Wextra','-Werror','-Wno-deprecated-declarations','-fsanitize=address,undefined',
        '-I'+str(path),'-Imain','-Imain/book','-Itools/weread_stubs',
        'tools/test_weread_crypto.c','main/book/book_weread_crypto.c',str(path/'platform.c'),
        '-lz',*libs,'-o',str(path/'test')],cwd=root,check=True)
    subprocess.run([str(path/'test')],cwd=root,check=True)
print('PASS: production platform AES-CBC/PSA-SHA256 glue agrees with independent system primitives on all protocol vectors')
