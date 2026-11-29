#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
from pathlib import Path
import os,subprocess
root=Path(__file__).resolve().parents[1];out=root/'build/weread-tests/shelf-ids'
out.mkdir(parents=True,exist_ok=True)
args=[os.environ.get('CC','cc'),'-pthread','-std=c11','-D_DEFAULT_SOURCE','-Wall','-Wextra','-Werror','-Wno-deprecated-declarations','-g','-fsanitize=address,undefined','-fno-omit-frame-pointer','-Imain','-Imain/weread','-Imain/book','-Itools/weread_stubs',str(root/'tools/test_weread_shelf_ids.c'),'main/weread/weread_store.c','main/weread/weread_auth.c','main/weread/weread_client.c','main/book/book_weread_crypto.c','tools/weread_stubs/cJSON.c','-lz','-lm','-o',str(out/'hash_probe')]
subprocess.run(args,cwd=root,check=True);subprocess.run([str(out/'hash_probe')],cwd=root,check=True)
