# SPDX-License-Identifier: Apache-2.0
import copy
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
import sage_scene as scene
import sage_build as build
NATIVE=Path(os.environ.get('SAGE_M35_EXE',ROOT/'build/sage_m35_test')).resolve()
PACKER=Path(os.environ.get('SAGE_PACK_EXE',ROOT/'build/sage_pack')).resolve()
def gid(n):return f'{n:032x}'
def library():
    base={'id':gid(1),'entities':[{'id':gid(10),'label':'Door','components':[{'id':'transform','fields':[{'id':'position','type':'vec3','value':[1,0,0]}]}]}]}
    room={'id':gid(2),'entities':[{'id':gid(20),'label':'Room'}], 'instances':[
        {'id':gid(100),'prefab':gid(1),'parent':{'entity':gid(20)},'overrides':[{'entity':gid(10),'component':'transform','field':'position','type':'vec3','value':[9,0,0]}]},
        {'id':gid(101),'prefab':gid(1),'parent':{'entity':gid(20)}}]}
    variant={'id':gid(3),'base':gid(2),'overrides':[{'path':[gid(101)],'entity':gid(10),'component':'transform','field':'position','type':'vec3','value':[7,0,0]}]}
    return {'version':1,'prefabs':[base,room,variant]}

def native(*args):
    p=subprocess.run([str(NATIVE),*map(str,args)],capture_output=True,text=True,timeout=30)
    if p.returncode:raise AssertionError(p.stdout+p.stderr)

class PrefabTests(unittest.TestCase):
    def test_variants_nested_ids_order_and_rename(self):
        source=library();first,index=scene.compile_library(source,gid(3))
        changed=copy.deepcopy(source)
        changed['prefabs'].reverse()
        changed['prefabs'][1]['instances'].reverse()
        self.assertEqual(first,scene.compile_library(changed,gid(3))[0])
        source['prefabs'][0]['entities'][0]['label']='Renamed'
        self.assertEqual(index,scene.compile_library(source,gid(3))[1])
        self.assertNotEqual(first,scene.compile_library(source,gid(3))[0])
        self.assertEqual(len({r['entity'] for r in index}),3)

    def test_deleted_targets_cycles_types_and_duplicate_override_fail(self):
        variants=[]
        missing=library();missing['prefabs'][0]['entities']=[];variants.append(missing)
        cycle=library();cycle['prefabs'][0]['base']=gid(2);variants.append(cycle)
        duplicate=library();duplicate['prefabs'][2]['overrides']*=2;variants.append(duplicate)
        typed=library();typed['prefabs'][0]['entities'][0]['components'][0]['fields'][0]['type']='f32';variants.append(typed)
        for source in variants:
            with self.subTest(source=source),self.assertRaises((scene.SceneError,TypeError)):
                scene.compile_library(source,gid(3))
        parent=library();parent['prefabs'][0]['entities'][0]['parent']={'entity':gid(10)}
        with self.assertRaisesRegex(scene.SceneError,'parent cycle'):scene.compile_library(parent,gid(1))

    def test_reference_remapping_and_null_reference(self):
        source=library()
        source['prefabs'][0]['entities'][0]['components'].append({'id':gid(500),'fields':[
            {'id':gid(501),'type':'ref','value':{'entity':gid(10)}}]})
        data,index=scene.compile_library(source,gid(2))
        targets={row['entity'] for row in index if row['path']}
        refs=[]
        for off in range(64,len(data),128):
            if struct.unpack_from('<I',data,off+48)[0]==1001:
                lo,hi=struct.unpack_from('<QQ',data,off+72)
                refs.append(f'{hi:016x}{lo:016x}')
        self.assertEqual(set(refs),targets)
        self.assertEqual(scene.encode_value('ref',{'entity':scene.ZERO},{}),(1001,b'\0'*32))

    def test_quotas_nonfinite_and_builtin_types(self):
        with self.assertRaisesRegex(scene.SceneError,'quota'):scene.compile_library(library(),gid(3),max_records=1)
        with self.assertRaisesRegex(scene.SceneError,'quota'):scene.Compiler(library(),max_entities=2).expand(gid(3))
        for value in ([float('nan'),0,0],[float('inf'),0,0],[1e300,0,0]):
            source=library();source['prefabs'][0]['entities'][0]['components'][0]['fields'][0]['value']=value
            with self.assertRaises(scene.SceneError):scene.compile_library(source,gid(3))
        source=library();source['prefabs'][0]['entities'][0]['components'][0]['fields'][0]['type']='u32'
        with self.assertRaises(scene.SceneError):scene.compile_library(source,gid(3))

@unittest.skipUnless(NATIVE.is_file(),'build sage_m35_test')
class RuntimeTests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory(prefix='m35-prefab-');self.addCleanup(self.tmp.cleanup);self.root=Path(self.tmp.name)
    def test_cooked_nested_instances_survive_native_reimport_and_undo(self):
        source=library();old,index=scene.compile_library(source,gid(2));(self.root/'old.wld').write_bytes(old)
        source['prefabs'][0]['entities'][0]['label']='Reimported'
        source['prefabs'][0]['entities'][0]['components'][0]['fields'][0]['value']=[40,0,0]
        updated,new_index=scene.compile_library(source,gid(2));(self.root/'new.wld').write_bytes(updated);self.assertEqual(index,new_index)
        entry=next(e for e in index if e['path']==[gid(101)])
        native('--fixture',self.root/'old.wld',uuid.UUID(entry['entity']),1)
        native('--reimport',self.root/'old.wld',self.root/'new.wld',uuid.UUID(entry['entity']),40)
        override=next(e for e in index if e['path']==[gid(100)])
        native('--fixture',self.root/'new.wld',uuid.UUID(override['entity']),9)

    @unittest.skipUnless(PACKER.is_file(),'build sage_pack')
    def test_m34_cached_pack_to_runtime(self):
        source=library();p=self.root/'library.json';p.write_text(json.dumps(source))
        manifest={'version':1,'target':'desktop-vulkan','assets':[{'id':gid(900),'path':'scenes/test','importer':'scene','source':'library.json','settings':{'root':gid(2)}}]}
        (self.root/'manifest.json').write_text(json.dumps(manifest));build.atomic_write(self.root/'lock.json',build.canonical(build.pin(PACKER,None,'m35-test')))
        command=[sys.executable,'-B',str(ROOT/'tools/sage_build.py'),'build',str(self.root/'manifest.json'),'--lock',str(self.root/'lock.json'),'--packer',str(PACKER),'--cache',str(self.root/'cache'),'--output',str(self.root/'game.sagepack'),'--report',str(self.root/'report.json')]
        for cold in (True,False):
            result=subprocess.run(command,capture_output=True,text=True,timeout=40);self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            self.assertEqual(build.read_json(self.root/'report.json')['counts']['cooked'],int(cold))
        _,index=scene.compile_library(source,gid(2));entry=next(e for e in index if e['path']==[gid(100)])
        native('--fixture',self.root/'game.sagepack',uuid.UUID(entry['entity']),9)
        source['prefabs'][0]['entities'][0]['components'][0]['fields'][0]['value']=[40,0,0];p.write_text(json.dumps(source))
        result=subprocess.run(command,capture_output=True,text=True,timeout=40);self.assertEqual(result.returncode,0,result.stdout+result.stderr)
        untouched=next(e for e in index if e['path']==[gid(101)])
        native('--fixture',self.root/'game.sagepack',uuid.UUID(untouched['entity']),40)

if __name__=='__main__':unittest.main()
