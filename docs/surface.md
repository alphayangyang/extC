# 内部成员一览（透明清单）

标准库成员**缺省公开**，源码写 `@private` 才是内部。本页列出这些内部成员：它们跨模块不可见，
也不受兼容性承诺保护，重构时不预告。

生成方式：`tools/manual_surface.py`；`check.sh` 保证本页与源码一致。

公开面共 1037 个成员，其中内部 247 个：

## prelude

- `pcg32.inc`（字段）

## std::coro::scheduler

- `loop.ep`（字段）

## std::data::buf

- `-.bufClassBytes`（方法）
- `borrowGuard.b`（字段）
- `borrowGuard.p`（字段）
- `borrowGuard.release`（方法）
- `buf.cap`（字段）
- `buf.dropRefs`（方法）
- `buf.max`（字段）
- `buf.mem`（字段）
- `buf.moveTo`（方法）
- `buf.moves`（字段）
- `buf.n`（字段）
- `buf.pins`（字段）
- `buf.reserved`（字段）
- `buf.vals`（字段）

## std::data::dense

- `-.denseClassBytes`（方法）
- `block.bytes`（字段）
- `block.cap`（字段）
- `block.cnt`（字段）
- `block.dropRange`（方法）
- `block.dropRefs`（方法）
- `block.mem`（字段）
- `block.shrinkTo`（方法）
- `block.vals`（字段）

## std::data::hashMap

- `-.bucketOf`（方法）
- `-.byteAt`（方法）
- `-.byteSet`（方法）
- `-.ctrlOf`（方法）
- `-.ctz64`（方法）
- `-.zeroBytes`（方法）
- `hashMap.cap`（字段）
- `hashMap.findSlot`（方法）
- `hashMap.findSlotH`（方法）
- `hashMap.keys`（字段）
- `hashMap.n`（字段）
- `hashMap.probeRange`（方法）
- `hashMap.removeAt`（方法）
- `hashMap.slotFor`（方法）
- `hashMap.slotRange`（方法）
- `hashMap.tag`（字段）
- `hashMap.vals`（字段）

## std::data::map

- `linMap.cap`（字段）
- `linMap.findSlot`（方法）
- `linMap.keys`（字段）
- `linMap.n`（字段）
- `linMap.vals`（字段）
- `map.bn`（方法）
- `map.borrowLeft`（方法）
- `map.borrowRight`（方法）
- `map.childSlot`（方法）
- `map.cntOf`（方法）
- `map.dropChild`（方法）
- `map.freeHead`（字段）
- `map.freeNode`（方法）
- `map.growStores`（方法）
- `map.kc`（字段）
- `map.kd`（方法）
- `map.keys`（字段）
- `map.kids`（字段）
- `map.kidsCnt`（方法）
- `map.kl`（字段）
- `map.kn`（方法）
- `map.kn_`（字段）
- `map.kx`（字段）
- `map.leafFor`（方法）
- `map.leafOf`（方法）
- `map.lowerIn`（方法）
- `map.mergeLeft`（方法）
- `map.mergeRight`（方法）
- `map.n`（字段）
- `map.ncap`（字段）
- `map.newNode`（方法）
- `map.nnodes`（字段）
- `map.nx`（方法）
- `map.path`（字段）
- `map.root`（字段）
- `map.setCnt`（方法）
- `map.setKey`（方法）
- `map.setKid`（方法）
- `map.setLeaf`（方法）
- `map.setN`（方法）
- `map.setNext`（方法）
- `map.setVal`（方法）
- `map.side`（字段）
- `map.subMinKey`（方法）
- `map.vn`（方法）

## std::data::partitioned

- `partitionedMap.out`（字段）
- `partitionedMap.slots`（字段）

## std::data::vector

- `vector.b`（字段）
- `vectorGuard.g`（字段）

## std::fs

- `-.inSave`（方法）

## std::hash::digest

- `-.hmacSha1`（方法）
- `-.hmacSha256`（方法）
- `-.pRotl`（方法）
- `-.pRotr`（方法）
- `-.sha1Hex`（方法）
- `-.sha1Sum`（方法）
- `-.sha256Hex`（方法）
- `-.sha256Sum`（方法）
- `sha1State.buf`（字段）
- `sha1State.pBlockAt`（方法）
- `sha256State.buf`（字段）
- `sha256State.pBlockAt`（方法）

## std::io

- `-.accDigit`（方法）
- `-.errWrite`（方法）
- `-.fillState`（方法）
- `-.fmtI64`（方法）
- `-.isSpaceByte`（方法）
- `-.nextI64StateSlow`（方法）
- `-.peekNumberStart`（方法）
- `reader.newlineAfter`（方法）
- `terminal.rawbuf`（字段）
- `terminal.saved`（字段）
- `writer.buf`（字段）
- `writer.cap`（方法）

## std::json

- `-.fmtI64`（方法）
- `-.fmtU64`（方法）
- `-.pCount`（方法）
- `-.pFirst`（方法）
- `-.pHex`（方法）
- `-.pKeyEq`（方法）
- `-.pNext`（方法）
- `-.pNth`（方法）
- `-.pSetNext`（方法）
- `-.pUtf8`（方法）
- `builder.afterKey`（字段）
- `builder.buf`（字段）
- `builder.commaMask`（字段）
- `builder.depth`（字段）
- `builder.n`（字段）
- `builder.pStr`（方法）
- `builder.puts`（方法）
- `builder.sep`（方法）
- `doc.nodes`（字段）
- `doc.st`（字段）
- `parser.depth`（字段）
- `parser.fail`（方法）
- `parser.lit`（方法）
- `parser.newNum`（方法）
- `parser.newStr`（方法）
- `parser.pArray`（方法）
- `parser.pObject`（方法）
- `parser.skipWs`（方法）
- `parser.value`（方法）
- `value.nodes`（字段）

## std::loop

- `timer.t0`（字段）
- `timers.n`（字段）

## std::mem

- `-.pRoundUp`（方法）
- `plate.pAllocOff`（方法）
- `plate.pLoan`（方法）
- `plate.pOffOf`（方法）

## std::net

- `-.eqCI`（方法）
- `-.findSub`（方法）
- `-.headerBlockEnd`（方法）
- `-.headerEnd`（方法）
- `-.hexVal`（方法）
- `-.isSpace`（方法）
- `-.lower`（方法）
- `-.pAppend`（方法）
- `-.pPow2`（方法）
- `-.putBytes`（方法）
- `-.putI64`（方法）
- `-.shiftToFront`（方法）
- `session.buf`（字段）

## std::proc

- `-.statusCode`（方法）
- `child.chunk`（字段）
- `child.closeFds`（方法）
- `child.code`（字段）
- `child.cpid`（字段）
- `child.inFd`（字段）
- `child.line`（字段）
- `child.lineBreak`（方法）
- `child.outFd`（字段）
- `child.reaped`（字段）
- `child.sawEof`（字段）
- `child.takeLine`（方法）
- `child.takeWhole`（方法）

## std::sys::rt

- `-.cellFreeAll`（方法）
- `-.cellGen`（方法）
- `-.cellNew`（方法）
- `-.cellPublish`（方法）
- `-.cellRegister`（方法）
- `-.cellSnapshot`（方法）
- `-.chanClose`（方法）
- `-.chanFd`（方法）
- `-.chanFreeAll`（方法）
- `-.chanGrow`（方法）
- `-.chanNew`（方法）
- `-.chanOom`（方法）
- `-.chanRegister`（方法）
- `-.chanSend`（方法）
- `-.chanTake`（方法）
- `-.eventfdDrain`（方法）
- `-.eventfdRaise`（方法）
- `-.snapAt`（方法）
- `-.snapClone`（方法）
- `-.snapDrop`（方法）
- `-.snapFreeAll`（方法）
- `-.snapLen`（方法）
- `-.snapNew`（方法）
- `-.snapOom`（方法）
- `-.snapRegister`（方法）
- `-.snapRelease`（方法）
- `-.snapReleaseEx`（方法）
- `-.snapRetain`（方法）
- `-.snapUnregister`（方法）

## std::sys::thr

- `-.thrDieTask`（方法）
- `-.thrLiveEnter`（方法）
- `-.thrLiveLeave`（方法）
- `-.thrStackFloor`（方法）

## std::text::string

- `-.classBytes`（方法）
- `-.pDec`（方法）
- `-.pDec6`（方法）
- `-.pEnc`（方法）
- `-.pEnc6`（方法）
- `string.alloc`（方法）
- `string.big`（字段）
- `string.cap`（字段）
- `string.freeStorage`（方法）
- `string.frozen`（方法）
- `string.n`（字段）
- `string.pNumeric`（方法）
- `string.pPoison`（方法）
- `string.pStale`（方法）
- `string.pins`（字段）
- `string.pushByte`（方法）
- `string.sByte`（方法）
- `string.sSet`（方法）
- `string.small`（字段）
- `stringGuard.p`（字段）
- `stringGuard.release`（方法）
- `stringGuard.s`（字段）

## std::tui

- `-.csiLetter`（方法）
- `-.csiTilde`（方法）
- `-.ioctlRaw`（方法）
- `-.readByte`（方法）
- `-.readEscape`（方法）
- `-.setNonblock`（方法）
- `screen.enterAlt`（方法）
- `screen.fd`（字段）
- `screen.on`（字段）
- `screen.t`（字段）

## std::weak

- `weak.addr`（字段）
- `weak.gen`（字段）
- `weak.ofWords`（方法）
- `weak.tag`（字段）

