"""Actual native arrivals, wagon-only service inheritance and recoupling, with reload."""
from pathlib import Path
import argparse,json,os,re,shutil,subprocess
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--test-signal-style',action='store_true',help='Require a real NewGRF path signal style in the signal driving scenario')
p.add_argument('--upgrade-layer-fixture',action='store_true',help='Exercise underground upgrades, layer clearing, bare-ground depot and grade portal')
p.add_argument('--build-dir',type=Path,required=True)
p.add_argument('--baseset',type=Path,required=True)
p.add_argument('--output',type=Path,required=True)
p.add_argument('--station-grf-config',type=Path,help='Build the bridge demo with a buildable custom station from this configuration')
p.add_argument('--modes',default='multi-platform,multi-platform-bidi,underground-rail,underground-return,joined-platform,stacked-platform,bridge-platform,bridge-layers,station,split,split-implicit,split-legacy-carrier,split-load,split-both,split-dispatch,split-dispatch-shared,split-dispatch-shared-both,split-dispatch-shared-schedule,recouple,recouple-waypoint,recouple-waypoint-late,recouple-checkpoint,recouple-checkpoint-reversed,recouple-checkpoint-partner,recouple-slot,recouple-slot-full')
a=p.parse_args();here=Path(__file__).resolve().parent;r=here.parents[1];b=a.build_dir.resolve();out=a.output.resolve();out.mkdir(parents=True,exist_ok=True)
for folder,source in [('lang',b/'lang'),('baseset',a.baseset.resolve())]:shutil.copytree(source,out/folder,dirs_exist_ok=True)
s=(r/'src/openttd.cpp').read_text(encoding='utf8')
s=s.replace('#include "safeguards.h"',f'#include "{here.as_posix()}/native.h"\nvoid StationServiceDrivingTick();\n#include "newgrf_newsignals.h"\n#include "safeguards.h"',1)
s=s.replace('void StateGameLoop()\n{','void StateGameLoop()\n{\n StationServiceDrivingTick();',1)
s+=f'\n#include "{here.as_posix()}/native.inc"\n#include "{here.as_posix()}/service_driving.inc"\n'
cpp=out/'driver.cpp';obj=out/'driver.obj';cpp.write_bytes(s.encode('utf8'))
cmd=next(c['command'] for c in json.loads((b/'compile_commands.json').read_text()) if c['file'].replace('\\','/').endswith('/src/openttd.cpp'))
cc=cmd[:cmd.index(' -D')].strip().strip('"');flags=cmd[:cmd.index(' -o ')]
rsp=out/'compile.rsp';rsp.write_text(flags[flags.index(' -D'):]+f' -I"{r.as_posix()}/src" -o "{obj.as_posix()}" -c "{cpp.as_posix()}"',encoding='utf8');subprocess.run([cc,'@'+str(rsp)],cwd=b,check=True)
section=next(s for s in (b/'build.ninja').read_text().split('\n\n') if s.startswith('build runtime/openttd.exe:'))
linked=section.splitlines()[0].split(': ',1)[1].split(' ',1)[1].split(' |')[0].replace('CMakeFiles/openttd_lib.dir/src/openttd.cpp.obj','"'+obj.as_posix()+'"')
rsp=out/'link.rsp';rsp.write_text(linked+' '+re.search(r'^  LINK_LIBRARIES = (.*)$',section,re.M)[1],encoding='utf8');exe=out/'service-driving.exe'
subprocess.run([cc,'-O3','-mwindows','-fstack-protector','@'+str(rsp),'-o',str(exe)],cwd=b,check=True)
(out/'test.cfg').write_text((a.station_grf_config or (here/'regression.cfg')).read_text(),encoding='utf8');results=[]
for mode in a.modes.split(','):
 case=out/mode;case.mkdir(exist_ok=True)
 for reload in [False,True]:
  env={k:v for k,v in os.environ.items() if not k.startswith('PXP_')};env.update(PXP_SERVICE_MODE=mode,PXP_STRICT='basic',PXP_DEMO_OUTPUT=str(case))
  if a.test_signal_style: env['PXP_TEST_SIGNAL_STYLE']='1'
  if a.upgrade_layer_fixture: env.update(PXP_UPGRADE_PLATFORM='1',PXP_GRADE_MOUTH='1')
  if mode=='underground-depot':env['PXP_DEPOT_TEST']='1'
  if mode=='underground-waypoint-stop':env['PXP_WAYPOINT_STOP']='1'
  if mode in ('underground-depot','underground-facility','underground-waypoint-stop'):env.update(PXP_SERVICE_MODE='facility-driving' if reload else 'underground-orders',PXP_UNDERGROUND_ORDER_TEST='1',PXP_FACILITY_TEST='1')
  if mode=='underground-claims':env.update(PXP_SERVICE_MODE='underground-orders',PXP_UNDERGROUND_ORDER_TEST='1',PXP_RESERVATION_SAVE='1')
  if mode=='underground-signal-driving':env['PXP_BURIED_SIGNALS']='1'
  if mode in ('underground-junction-driving','underground-signal-driving'):env['PXP_SERVICE_MODE']='underground-junction-driving' if reload else 'underground-orders'
  if mode in ('underground-orders','underground-junction-driving','underground-signal-driving'):env['PXP_UNDERGROUND_ORDER_TEST']='1'
  if a.station_grf_config:env['PXP_CUSTOM_BRIDGE_STATION']='1'
  argv=[str(exe),'-v','null:until_exit','-s','null','-m','null','-x','-X','-Q','-c',str(out/'test.cfg')]
  if a.station_grf_config:argv.remove('-Q')
  if reload:
   env['PXP_SERVICE_RELOAD']='1';argv+=['-g',str(case/('claims.sav' if mode=='underground-claims' else 'station-orders.sav' if mode in ('underground-orders','underground-junction-driving','underground-signal-driving','underground-facility','underground-depot','underground-waypoint-stop') else 'underground.sav' if mode.startswith('underground-') else 'bridge-platform.sav' if mode in ('bridge-platform','joined-platform','stacked-platform','multi-platform','multi-platform-bidi') else 'bridge-overlap.sav' if mode=='bridge-layers' else 'service-first.sav' if mode=='station' else 'couple-checkpoint-waiting.sav' if mode.startswith('recouple-checkpoint') else 'service-split.sav'))]
  else:argv+=['-e']
  with (case/('reload-stderr.log' if reload else 'stderr.log')).open('w') as f:run=subprocess.run(argv,cwd=out,env=env,stdout=f,stderr=f,creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),timeout=90)
  log=case/('movement.log' if reload and mode in ('underground-junction-driving','underground-signal-driving','underground-facility','underground-depot','underground-waypoint-stop') else 'reload.log' if reload else 'run.log');lines=log.read_text(encoding='utf8').splitlines() if log.is_file() else [];last=lines[-1] if lines else 'No driving events; see stderr log'
  results.append(dict(mode=mode,reload=reload,returncode=run.returncode,result=last));(out/'results.json').write_text(json.dumps(results,indent=2),encoding='utf8');print(results[-1],flush=True)
  if reload and mode == 'bridge-layers':
   def snapshot(file): return [line for line in file.read_text(encoding='utf8').splitlines() if line.startswith('SNAP ')]
   before = snapshot(case/'run.log')
   assert before and before == snapshot(log), 'bridge crossing changed on reload'
  assert run.returncode==0 and last.startswith('STRICT PASS'),str(log)
  if reload and mode == 'underground-depot':
   argv[-1]=str(case/'serviced.sav')
   with (case/'service-reload.log').open('w') as f:
    run=subprocess.run(argv,cwd=out,env=env,stdout=f,stderr=f,creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),timeout=90)
   assert run.returncode == 0 and (case/'movement.log').read_text().splitlines()[-1].startswith('STRICT PASS')
  if reload and mode in ('underground-junction-driving','underground-signal-driving'):
   env['PXP_JUNCTION_CROSSING']='1'
   argv[-1]=str(case/'junction-crossing.sav')
   with (case/'crossing-stderr.log').open('w') as f:
    run=subprocess.run(argv,cwd=out,env=env,stdout=f,stderr=f,creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),timeout=90)
   last=(case/'crossing-reload.log').read_text().splitlines()[-1]
   assert run.returncode==0 and last.startswith('STRICT PASS'),last
   results.append(dict(mode=mode,checkpoint='turnout',returncode=run.returncode,result=last))
   (out/'results.json').write_text(json.dumps(results,indent=2),encoding='utf8')
   print(results[-1],flush=True)
