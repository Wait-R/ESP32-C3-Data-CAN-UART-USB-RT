import {StressRun} from '../src/engine/stress.ts'
import assert from 'node:assert/strict'
import {test} from 'node:test'
import {CanTracker, newCanState, hasReceipts} from '../src/engine/can.ts'
import {defaultConfig, validateChange} from '../src/engine/types.ts'
import {decodeHistory, historyViews, hasHistory, historyRequest, historyBlock} from '../src/engine/history.ts'
import {crc, Decoder, concat, encode, gate, managementBody, supportsManagement, hasRadioStatus, op, packCan, radioStatus, snapshot, uart7, Uart7Decoder} from '../src/engine/codec.ts'
import {fileLimits, filePlan} from '../src/engine/file.ts'
import {Capture, Samples, Integrity, checksum, compose, encoder, hex, unhex, parseFrame, saveTrace, loadTrace, checkParser} from '../src/data.ts'

test('configuration validation follows firmware for bound encryption, pairing direction and local routes',()=>{
  const cfg=defaultConfig()
  const a={...cfg,mode:5}, b={...cfg,mode:6}
  assert.throws(()=>validateChange(cfg,true,{...cfg,enc:false}),/加密/)
  assert.doesNotThrow(()=>validateChange(cfg,false,{...cfg,enc:false}))
  assert.throws(()=>validateChange(cfg,true,a,b),/路径/)
  assert.throws(()=>validateChange(cfg,true,a,{...a,enc:false}),/加密/)
  for(const mode of [3,4]){
    const local={...cfg,mode}
    assert.throws(()=>validateChange(cfg,true,local,local),/方向/)
    assert.doesNotThrow(()=>validateChange(cfg,true,local,{...local,usbEnd:false}))
  }
  assert.doesNotThrow(()=>validateChange(cfg,true,a,a))
})
test('history snapshots survive loss in one session and never cross binding or port sessions',()=>{
  const a={path:'COM41'},b={path:'COM41'}
  const views=historyViews(a,'A/B/1')
  views.set('1-4',{mac:'B',rows:[1,2,3]})
  assert.equal(historyViews(a,'').get('1-4').mac,'B')
  assert.deepEqual(historyViews(a,'A/B/1').get('1-4').rows,[1,2,3])
  assert.equal(historyViews(b,'A/B/1').size,0)
  assert.equal(historyViews(a,'A/B/2').size,0)
  assert.equal(historyViews(a,'A/B/1').size,0)
})
test('2.2 management envelope addresses a confirmed peer, little endian generation and raw MAC',()=>{
  const b=new Uint8Array(140)
  b.set([0x34,0xAB],38)
  b.set([2,0,0,1,0xfe,0xff],58)
  const local=snapshot(b).status
  const peer={mac:'02:00:00:01:FE:FF'}
  assert.equal(local.binding,0xAB34)
  const identity=Uint8Array.of(0x34,0xAB,2,0,0,1,0xfe,0xff)
  const body=(op,data)=>managementBody(op,data,local,peer)
  assert.deepEqual(body(op.enter,gate),gate)
  for(let kind=op.read;kind<=op.history;kind++){
    if(kind===op.start)continue
    assert.deepEqual(body(kind,new Uint8Array()),gate)
  }
  for(const [k,data] of [[op.apply,new Uint8Array(104)],[op.start,Uint8Array.of(2)],[op.history,historyRequest(1,1,99)]]){
    assert.deepEqual(body(k,data),concat(gate,identity,data))
    assert.throws(()=>managementBody(k,data,local,null),/身份/)
    assert.throws(()=>managementBody(k,data,{...local,peer:'01'},peer),/身份/)
  }
  assert.deepEqual(body(op.apply,new Uint8Array(52)),concat(gate,new Uint8Array(52)))
  assert.deepEqual(body(op.history,historyRequest(1,0,0)),concat(gate,historyRequest(1,0,0)))
  assert.throws(()=>body(op.can,new Uint8Array(14)))
  for(const version of ['2.1.0','2.0.6','3.0.0','2.2.x']) assert.equal(supportsManagement(version),false)
  for(const version of ['2.2.0','2.2.1','2.10.0']) assert.equal(supportsManagement(version),true)
})

test('history queries require a stable configuration session, correct side and firmware version',()=>{
  const s={state:'open',mode:'config',status:{fw:'2.1.0',linked:true,peer:'B'},remote:{fw:'2.1.0',mac:'B'}}
  assert.equal(historyBlock(s,1),'')
  s.remote.fw='2.0.7'
  assert.ok(!hasHistory('2.0.7') && hasHistory('2.1.0') && hasRadioStatus('2.1.0'))
  assert.equal(historyBlock(s,0),'')
  assert.match(historyBlock(s,1),/固件/)
  s.remote.mac='C'
  assert.match(historyBlock(s,1),/对端/)
  s.mode='test'
  assert.match(historyBlock(s,0),/配置/)
  assert.deepEqual([...historyRequest(2,1,0x12345678)],[1,2,0x78,0x56,0x34,0x12])
  for (const args of [[5,0,0],[3,2,0],[2,false,0],[4,1,1],[2,1,-1],[2,1,0x100000000],[3,0,0.5]])
    assert.throws(()=>historyRequest(...args))
})
test('history page schema, CRC, signed samples, rollover, order and cursor validation',()=>{
  const d=Buffer.alloc(72)
  d.set([1,2,2,3])
  d.writeUInt32LE(0xffffffff,4)
  d.writeUInt32LE(1,8)
  d.writeUInt32LE(0xffffffff,40)
  d.writeInt16LE(-53,20)
  d.writeInt8(-89,26)
  d[29]=99
  d.writeUInt16LE(300,34)
  d.writeInt16LE(-32768,52)
  d[61]=255
  function seal(){
    for(const i of [8,40]) d.writeUInt32LE(crc(d.subarray(i,i+28)),i+28)
  }
  seal()
  const page=decodeHistory(d,2,3)
  assert.equal(page.next,0xffffffff)
  assert.equal(page.flags,3)
  assert.deepEqual(page.rows.map(r=>[r.temp,r.rssi,r.online,r.span]),[[-5.3,-89,99,300],[null,null,null,0]])
  assert.throws(()=>decodeHistory(d,1))
  assert.throws(()=>decodeHistory(d,2,1))
  assert.throws(()=>decodeHistory(d.subarray(0,-1),2))
  d[28]++
  assert.throws(()=>decodeHistory(d,2),/校验/)
  d[29]=101
  seal()
  assert.throws(()=>decodeHistory(d,2),/在线率/)
  d[29]=80
  d[4]=1
  seal()
  assert.throws(()=>decodeHistory(d,2),/游标/)
  for(const seq of [1,2,0]){
    d.writeUInt32LE(seq,40)
    seal()
    assert.throws(()=>decodeHistory(d,2),/顺序/)
  }
})
test('lifetime counters survive JSON without IEEE-754 rounding, empty unmounted pages stay distinct',()=>{
  const bytes=Buffer.alloc(168)
  bytes.set([1,4,1,0])
  bytes.writeInt16LE(-32768,16)
  bytes.writeBigUInt64LE(0xffffffffffffffffn,32)
  bytes.writeBigUInt64LE(0x1234567890abcdefn,152)
  const page=JSON.parse(JSON.stringify(decodeHistory(bytes,4)))
  assert.equal(page.rows[0].rxBytes,'18446744073709551615')
  assert.equal(page.rows[0].ntcFaults,0x1234567890abcdefn.toString())
  assert.equal(page.rows[0].peak,null)
  assert.equal(page.flags,0)
  assert.deepEqual(decodeHistory(Uint8Array.of(1,3,0,0,0,0,0,0),3).rows,[])
  assert.throws(()=>decodeHistory(bytes,4,1))
  assert.throws(()=>decodeHistory(bytes.subarray(0,-1),4))
})

test('LEAVE identifies the raw tail exactly across every split, including seven-bit tags',()=>{
  const reply=encode(op.leave|128,12,Uint8Array.of(0))
  const raw=Uint8Array.of(0x40,0x50,0,0x7f,0x4c,0x53,0x5f)
  for(const seven of [false,true]){
    const wire=seven?uart7(reply):reply
    for(let split=0;split<wire.length;split++){
      const d=new Decoder(),line=new Uart7Decoder(),ends=[]
      const left=wire.slice(0,split)
      d.feed(seven?line.feed(left):left,()=>assert.fail('partial reply'))
      const right=concat(wire.slice(split),raw)
      const used=d.feed(seven?line.feed(right,ends):right,(k,id,b)=>{
        assert.deepEqual([k,id,...b],[132,12,0])
        return 'raw'
      })
      assert.deepEqual(right.slice(seven?ends[used-1]:used),raw)
      assert.equal(d.pending.length,0)
    }
  }
})
test('actual radio, fallback, retry and pending flags are per device, legacy firmware stays passive',()=>{
  assert.equal(hasRadioStatus('2.0.5'),false)
  assert.equal(hasRadioStatus('2.0.6'),true)
  const [a,b]=radioStatus(Uint8Array.of(2,3,9,3,0,1,23,0))
  assert.deepEqual(a,{active:'balanced',target:'long',saved:'long',powered:true,retrying:false,wiredFault:false,fallback:true,pending:false,retained:false,mismatch:false})
  assert.deepEqual(b,{active:null,target:'fast',saved:'auto',powered:true,retrying:true,wiredFault:true,fallback:false,pending:true,retained:false,mismatch:false})
  assert.ok(radioStatus(Uint8Array.of(1,1,65,0))[0].mismatch)
  const [recoverable]=radioStatus(Uint8Array.of(1,1,33,0))
  assert.ok(recoverable.retained && !recoverable.pending)
  assert.equal(radioStatus(Uint8Array.of(0,0,0,2))[0].powered,false)
  for(const bad of [[],[1,1,0],[1,1,0,0,0],[1,4,0,0],[4,0,1,1],[1,1,0,5]])
    assert.throws(()=>radioStatus(Uint8Array.from(bad)))
})
test('file pacing respects the active UART, parity and stop bits, remote limits and slow custom caps',()=>{
  const options={baud:115200,bits:8,parity:'none',stop:1}
  const m5={options,status:{viaUSB:true},config:{...options,mode:5,baud:921600}}
  assert.equal(fileLimits({options}).automatic,10000)
  assert.deepEqual(filePlan(fileLimits(m5),0),{limit:80000,chunk:2000})
  const peer={baud:9600,bits:7,parity:'even',stop:2}
  const m3={...m5,config:{...options,mode:3,usbEnd:true},peer}
  assert.equal(fileLimits(m3).max,Math.floor(9600/11))
  assert.equal(fileLimits({...m3,config:{...options,mode:1}}).max,Math.floor(9600/11))
  assert.deepEqual(filePlan(fileLimits(m3),20),{limit:20,chunk:1})
  assert.throws(()=>filePlan(fileLimits({...m3,peer:null}),0))
  for(const invalid of [-1,0.1,NaN,873,Infinity]) assert.throws(()=>filePlan(fileLimits(m3),invalid))
  assert.deepEqual(filePlan(fileLimits({...m5,config:{mode:7}}),0),{limit:0,chunk:4096})
})
test('CAN rejects malformed script fields, length mismatches, sparse arrays and payload in RTR',()=>{
  const f={id:0x123,ext:false,rtr:false,dlc:1,data:[1]}
  for(const invalid of [{ext:'true'},{rtr:0},{data:[1,2]},{data:[]},{data:null},{data:[256]},{rtr:true},{data:Array(1)}])
    assert.throws(()=>packCan({...f,...invalid}),/CAN 帧参数无效/)
  assert.equal(packCan({...f,ext:true,rtr:true,dlc:8,data:[]})[0],3)
})
test('CAN receipts correlate across wrap and reordering; timeouts and disconnects stay unknown',()=>{
  const t=new CanTracker(), view=newCanState()
  t.seq=65534
  const a=t.track(view,{id:1},0), b=t.track(view,{id:2},10)
  assert.deepEqual([a,b],[65535,1])
  t.receipt(view,b,Uint8Array.of(1))
  t.receipt(view,a,Uint8Array.of(99))
  t.receipt(view,b,Uint8Array.of(0))
  t.receipt(view,a,Uint8Array.of(0))
  assert.deepEqual(view.recent.map(r=>[r.id,r.state]),[[2,'failed'],[1,'ok']])
  const c=t.track(view,{id:3},20)
  t.expire(view,3020)
  t.receipt(view,c,Uint8Array.of(0))
  t.track(view,{id:4},3030)
  t.stop(view)
  assert.deepEqual([view.pending,view.ok,view.failed,view.unknown],[0,1,1,2])
  for(let i=0;i<80;i++)t.receipt(view,t.track(view,{id:i}),Uint8Array.of(0))
  assert.equal(view.recent.length,64)
  assert.equal(view.ok,81)
})
test('CAN device counters require a matching query and both M04 endpoints must support feedback',()=>{
  const t=new CanTracker(),view=newCanState()
  t.query={seq:123,at:0}
  const raw=new Uint8Array(64)
  new DataView(raw.buffer).setUint32(24,0xf1234567,true)
  t.stats(view,122,raw)
  t.stats(view,123,raw.slice(0,63))
  assert.equal(view.updated,0)
  t.stats(view,123,raw)
  assert.equal(view.counters[6],0xf1234567)
  t.query={seq:124,at:0}
  t.expire(view,2000)
  assert.ok(view.stale)
  const s={config:{mode:4,usbEnd:true},peer:{mode:4,usbEnd:false},status:{fw:'2.0.5',viaUSB:true},remote:{fw:'2.0.4'}}
  assert.ok(!hasReceipts(s))
  s.remote.fw='2.0.5'
  assert.ok(hasReceipts(s))
  s.config.mode=6
  s.status.fw='2.0.4'
  assert.ok(!hasReceipts(s))
})
test('checksums use the designated presets and little-endian suffixes',()=>{
  const bytes=encoder.encode('123456789')
  const expected=['','F4','37 4B','26 39 F4 CB','DD','31']
  expected.forEach((s,i)=>assert.equal(hex(checksum(bytes,i)),s))
  assert.equal(hex(compose('0xAB CD',true,'\r\n')),'AB CD 0D 0A')
  for (const s of ['123','ffgz']) assert.throws(()=>unhex(s))
})
test('CAN IDs and DLC stay within classic CAN limits',()=>{
  const frame={id:'7ff',ext:false,rtr:false,dlc:1,value:'AA'}
  assert.deepEqual(parseFrame(frame),{id:2047,ext:false,rtr:false,dlc:1,data:[170]})
  assert.throws(()=>parseFrame({...frame,id:'800'}))
  assert.throws(()=>parseFrame({...frame,dlc:2}))
  assert.throws(()=>parseFrame({...frame,id:'20000000',ext:true}))
  assert.deepEqual(parseFrame({...frame,ext:true,id:'1fffffff',rtr:true,dlc:8}).data,[])
})
test('snapshot distinguishes reported radio power from link state and preserves the paired MAC',()=>{
  const b=new Uint8Array(140)
  b.set([1,2,3,4,5,6],58)
  for(const mode of [5,6]){
    b[24]=mode
    for(const flags of [0,0x40,0x80,0xc0]){
      b[64]=flags|0x20
      const {status}=snapshot(b)
      assert.equal(status.viaUSB,true)
      assert.equal(status.linked,false)
      assert.equal(status.peer,'01:02:03:04:05:06')
      assert.equal(status.radioRunning,flags&0x80?!!(flags&0x40):undefined)
    }
  }
})
test('snapshot labels classic CAN fault codes and retains the preceding pairing timeout',()=>{
  const b=new Uint8Array(140)
  for(let i=0;i<8;i++)b[100+i*5]=18+i
  assert.deepEqual(snapshot(b).status.history,[
    '配对超时','CAN 未收到 ACK','CAN 位错误','CAN 帧格式或填充错误','CAN 总线关闭',
    'CAN 仲裁失败','CAN 启动失败','CAN 发送失败',
  ].map(item=>'+0 s · '+item))
})
test('passive CAN decoder accepts every split, multiple frames, extended IDs and RTR',()=>{
  const f={id:0x123,ext:false,rtr:false,dlc:8,data:[0,1,2,3,4,5,6,7]}
  const g={id:0x1fffffff,ext:true,rtr:true,dlc:8,data:[]}
  const wire=concat(encode(op.can,0,packCan(f)),encode(op.can,0,packCan(g)))
  for(let i=0;i<=wire.length;i++){
    const d=new Decoder(),frames=[]
    d.feedCan(wire.slice(0,i),frame=>frames.push(frame))
    d.feedCan(wire.slice(i),frame=>frames.push(frame))
    assert.deepEqual(frames,[f,g])
    assert.equal(d.pending.length,0)
  }
})
test('passive CAN decoder rejects malformed packets, recovers from noise and discards partial data on reset',()=>{
  const f={id:0x123,ext:false,rtr:false,dlc:1,data:[42]}
  const body=packCan(f),good=encode(op.can,0,body),bad=good.slice()
  bad[bad.length-1]^=1
  const d=new Decoder(),frames=[]
  const push=bytes=>d.feedCan(bytes,frame=>frames.push(frame))
  push(good.slice(0,-1))
  d.reset()
  push(good.slice(-1))
  const noise=concat(
    bad,encode(op.bytes,0,body),encode(op.can,1,body),
    ...[[4,1,0,0,0,0,1],[0,9,0,0,0,0],[0,1,0,0,0,0],[0,0,0,8,0,0],[2,1,0,0,0,0,0]]
      .map(a=>encode(op.can,0,Uint8Array.from(a))),
    encode(op.can,0,new Uint8Array(1024)).slice(0,14),good)
  for(const byte of noise)push(Uint8Array.of(byte))
  assert.deepEqual(frames,[f])
})
test('capture decodes fragmented UTF-8 independently per direction and evicts oldest complete records',()=>{
  const a=new Capture(7,3)
  const bytes=encoder.encode('中')
  a.add('rx',bytes.subarray(0,2))
  a.add('tx',encoder.encode('!'))
  a.add('rx',bytes.slice(-1))
  assert.deepEqual(a.items().map(r=>r.text),['','!','中'])
  a.add('rx',new Uint8Array(5))
  assert.equal(a.dropped,1)
  assert.equal(a.size,7)
  assert.equal(a.items()[0].dir,'tx')
  a.clear()
  assert.equal(a.count,0)
})
test('trace round trip preserves direction, binary content and timing',()=>{
  const c=new Capture()
  c.add('tx',Uint8Array.of(1),undefined,100)
  c.add('rx',Uint8Array.of(2),undefined,120)
  c.add('tx',Uint8Array.of(0,255),undefined,175)
  assert.deepEqual(loadTrace(saveTrace(c.items(),'tx')),[
    {time:0,bytes:Uint8Array.of(1)},{time:75,bytes:Uint8Array.of(0,255)}])
  assert.throws(()=>loadTrace('{"version":1,"rows":[[10,"ff"],[9,"ff"]]}'))
})
test('parser assembles split frames, checks extent, handles endianness',()=>{
  const p={type:'Int16',stride:3,offset:1,little:false}
  checkParser(p)
  assert.throws(()=>checkParser({...p,offset:2}))
  const s=new Samples()
  s.push(Uint8Array.of(0,255),p)
  s.push(Uint8Array.of(255,0,0,42),p)
  s.push(Uint8Array.of(0,41,0),{...p,little:true})
  assert.deepEqual(s.points,[-1,42,41])
})
test('integrity counters distinguish duplicate, reordered, missing and damaged records',()=>{
  for(const can of [true,false]){
    const t=new Integrity(can?8:128,can)
    t.sent=6
    for(const n of [0,2,1,1,4,5]){
      const packet=t.packet(n)
      if(n===4)packet[packet.length-1]^=1
      if(can)t.push(packet)
      else{t.push(packet.slice(0,3));t.push(packet.slice(3))}
    }
    assert.equal(t.valid,4)
    assert.equal(t.corrupt,1)
    assert.equal(t.duplicate,1)
    assert.equal(t.reordered,1)
    assert.equal(t.skipped,can?0:128)
  }
})
test('7-bit UART integrity frames retain the full sequence across a byte boundary',()=>{
  const t=new Integrity(32,false,true)
  t.sent=0xffffffff
  for(const n of [0,127,128,0xabcdef12]){
    const packet=t.packet(n)
    assert.ok(packet.every(v=>v<128))
    t.push(packet)
  }
  assert.equal(t.valid,4)
})

const serial={baud:115200,bits:8,parity:'none',stop:1}
const usb={options:serial,config:{...serial,mode:3,usbEnd:true},status:{viaUSB:true},peer:{...serial,baud:9600}}
const uart={path:'UART',options:serial}
const runOptions={can:false,length:4096,period:10}

test('M03 drains fragmented 4096 B at 9600 8N1 after stopping at 300 ms and freezes the final rate',()=>{
  const run=new StressRun(usb,uart,runOptions,0)
  const bytes=run.packet()
  run.sent=1
  run.receive(bytes.slice(0,288),300)
  run.stop(300)
  run.poll(1801)
  const middle=run.snapshot(1801)
  assert.deepEqual([middle.phase,middle.inFlight,middle.timedOut,middle.valid],['draining',1,0,0])
  assert.equal(middle.drainLimitMs,5767)
  for(let i=288;i<bytes.length;i+=96){
    const end=Math.min(i+96,bytes.length)
    run.receive(bytes.slice(i,end),end*1000/960)
  }
  const final=run.snapshot(10000)
  assert.deepEqual([final.phase,final.receiver,final.inFlight,final.timedOut,final.valid],['complete','UART',0,0,1])
  assert.equal(final.sendMs,300)
  assert.equal(final.elapsedMs,4096*1000/960)
  assert.equal(Math.round(final.bytesPerSecond),960)
  run.receive(bytes,11000)
  assert.deepEqual(run.snapshot(12000),final)
})
test('stress drain uses the slower endpoint, bounds the wait, and rejects late RX even before the next tick',()=>{
  const slow={...uart,options:{...serial,baud:4800,parity:'even',stop:2}}
  for(const [s,d] of [[usb,slow],[slow,usb]]){
    const run=new StressRun(s,d,runOptions,0)
    run.sent=2
    run.stop(100)
    assert.equal(run.snapshot(200).drainLimitMs,1500+2*4096*1000/400)
  }
  const run=new StressRun(usb,uart,runOptions,0)
  run.sent=100
  run.stop(300)
  run.poll(60299)
  assert.equal(run.receiving,true)
  run.receive(run.packet(0),60301)
  const result=run.snapshot(61000)
  assert.deepEqual([result.phase,result.elapsedMs,result.valid,result.timedOut,result.inFlight],['timeout',60300,0,100,0])
})
test('damaged sequences, bad copies and timeouts are distinct, including a corrected retransmission',()=>{
  for(const can of [true,false]){
    const source=can?{...usb,config:{mode:6,can:20000}}:usb
    const run=new StressRun(source,uart,{...runOptions,can,length:32},0)
    run.sent=4
    run.stop(50)
    for(const n of [0,0,1,5]){
      const bad=run.packet(n)
      bad[bad.length-1]^=1
      run.receive(bad,100)
    }
    run.receive(run.packet(1),200)
    run.receive(run.packet(1),210)
    run.receive(run.packet(2),220)
    const m=run.snapshot(230)
    assert.deepEqual([m.valid,m.damaged,m.corrupt,m.duplicate,m.inFlight,m.timedOut],[2,1,4,1,1,0])
    if(can)assert.equal(m.drainLimitMs,1500+4*135/20)
    // An export can precede the next timer tick.
    const result=run.snapshot(10000)
    assert.deepEqual([result.inFlight,result.timedOut,result.damaged],[0,1,1])
  }
})
test('stop waits for the last write, permits synchronous loopback and distinguishes interrupted RX',()=>{
  for(const early of [true,false]){
    const run=new StressRun(usb,uart,runOptions,0)
    run.writing=true
    const bytes=run.packet()
    run.stop(10)
    if(early)run.receive(bytes,15)
    assert.equal(run.receiving,true)
    run.written(true,20)
    if(!early)run.receive(bytes,4200)
    const result=run.snapshot(5000)
    assert.deepEqual([result.phase,result.sent,result.valid,result.elapsedMs],['complete',1,1,early?20:4200])
  }
  const run=new StressRun(usb,uart,runOptions,0)
  run.sent=2
  run.receive(run.packet(0),10)
  run.stop(20)
  run.interrupt(500)
  run.receive(run.packet(1),1000)
  const m=run.snapshot(5000)
  assert.deepEqual([m.phase,m.interrupted,m.timedOut,m.elapsedMs],['interrupted',1,0,500])
})
