# Steam interfaces: what the game asks for, and with what arity

Read from `0x00C17B90`, the function that fills the struct at `0x05B6BE38`. It
takes the SteamClient from `SteamInternal_CreateInterface("SteamClient017")` and
then calls its creation methods, one per interface, each with a fixed argument
count. The strings are the interface version names the game passes.

| SteamClient slot | offset | arguments | creates |
|---|---|---|---|
| 5 | 0x14 | `user, pipe, name` (3) | `SteamUser019` |
| 8 | 0x20 | `user, pipe, name` (3) | `SteamFriends015` |
| 9 | 0x24 | `pipe, name` (2) | `SteamUtils008` |
| 10 | 0x28 | `user, pipe, name` (3) | `SteamMatchMaking009` |
| 11 | 0x2C | `user, pipe, name` (3) | `SteamMatchMakingServers002` |
| 13 | 0x34 | `user, pipe, name` (3) | `STEAMUSERSTATS_INTERFACE_VERSION011` |
| 15 | 0x3C | `user, pipe, name` (3) | `STEAMAPPS_INTERFACE_VERSION008` |

A representative call site, `0x00C17BC3`:

```
mov edx, [eax]              ; SteamClient vtable
push 0xea8ca0               ; "SteamUser019"
push edi                    ; pipe
push ebx                    ; user
call [edx + 0x14]           ; slot 5 - this in ecx
```

## Why one table cannot work

The objects these calls return are called back with *different* arities at the
same slot index:

```
0x00C7734E   push edi ; call [eax+0x20]        slot 8, ONE stack argument
0x00C17BD1   push name ; push pipe ; push user ; call [edx+0x20]   slot 8, THREE
```

The first is a created interface (`SteamUser019` or similar), the second is the
SteamClient itself. Two objects, two signatures, one slot index - so each
interface needs its own fake vtable, and the client's table is the one above.

## Where the interfaces live

`0x05B6BE6C` is `[0x05B6BE38 + 0x34]`, i.e. one of the fields `0x00C17B90`
fills. A first attempt returned a distinct object per name but left that field
null, because a wrong arity in the client's own table made `0x00C17B90` bail
before filling the later fields. The tables above are what it needs to get that
far.

## Next

Give each name its own table: the client table exactly as above, and the created
interfaces their own arities read the same way from their call sites
(`0x00C77310` and `0x00C77380` show slot 8 and slot 0x2C taking one argument
each). Then `SteamInternal_CreateInterface` can return per-name objects without
breaking the client pointer, which is what the earlier attempt got wrong.
