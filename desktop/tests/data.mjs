import assert from 'node:assert/strict'
import {test} from 'node:test'
import {CanTracker, newCanState, hasReceipts} from '../src/engine/can.ts'
import {Decoder, concat, encode, op, packCan, snapshot} from '../src/engine/codec.ts'
import {Capture, Samples, Integrity, checksum, compose, encoder, hex, unhex, parseFrame, saveTrace, loadTrace, checkParser} from '../src/data.ts'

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
