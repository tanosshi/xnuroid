# Calculator 3.24 — Swift symbol inventory (arm64, decrypted)

Import inventory taken before the app ran. It describes the binary, not loader coverage; see
[`calc-3.24-plan.md`](calc-3.24-plan.md) for status.

Undefined symbols: 3364. Module prefixes (mangled `$s<len><Module>`):

| module | symbols |
|---|---|
| SwiftUI | 1114 |
| Foundation | 407 |
| StoreKit | 288 |
| Combine | 60 |
| CryptoKit | 39 |
| SceneKit | 0 |
| UIKit | 1 |
| Swift | 0 |
| _Concurrency | 0 |

Lifecycle evidence: `_$s5UIKit17UIApplicationMain...` (UIKit lifecycle), `_$s7SwiftUI19UIHostingControllerC8rootViewACyxGx_tcfc` (SwiftUI hosted in UIKit),
SceneKit ObjC classes (`SCNView`, `SCNAction`, `SCNAnimationPlayer`, ...); `monster.scnassets/Numbers.scn` has 129 named geometries.

Theme JSONs contain only colors and character-pair spacing (kerning); no key layout. The 3.23 IPA is encrypted (SC_Info, cryptid 0).
