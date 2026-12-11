# MSVCP100: what the iostream layer actually needs

The game constructs `std::basic_ios<char>` / `basic_streambuf<char>` /
`ostream` objects and calls them virtually. The DLL is not translated, so the
runtime has to provide those objects — and that is not a stub job.

## Why zeroing fails

The obvious stub — zero the object, return `this` — destroys the vtable the
game then reads:

```
413e83  mov eax, [esi]        ; the object
413e85  mov edx, [eax+4]      ; a vtable slot
413e88  mov eax, [edx+esi+24]
```

With `[esi] = 0` this lands on guest address 4, which is zeros, and the next
`call` goes to 0. That is exactly the crash the first attempt produced.

## Vtables are data imports

`msvcp100.dll` exports the vtables themselves:

```
??_7?$basic_streambuf@DU?$char_traits@D@std@@@std@@6B@
??_7?$basic_ios@DU?$char_traits@D@std@@@std@@6B@
??_7ios_base@std@@6B@
```

The game imports them as **data**, so `mov eax, [__imp_??_7...]` must yield a
*pointer to a table*, not an import thunk. `rt.c` currently treats every IAT
slot as a function, which is wrong for these three.

## The real layout, read from `C:\Windows\SysWOW64\msvcp100.dll`

Export RVA of `??_7?$basic_streambuf@D...@6B@` = `0x17FC`, image base
`0x78050000`. Slots, with the method each entry resolves to (identical-code
folding means some names show as the `_W` twin):

| Slot | Method | Arguments (x86 thiscall) |
|---:|---|---|
| 0 | `~basic_streambuf` | 0 |
| 1 | `_Lock` | 0 |
| 2 | `_Unlock` | 0 |
| 3 | `pbackfail(int)` | 1 |
| 4 | (folded twin of 3) | 1 |
| 5 | default/`~` twin | 0 |
| 6 | `underflow()` | 0 |
| 7 | `uflow()` | 0 |
| 8 | `xsgetn(char*, int64)` | 2 |
| 9 | `xsputn(const char*, int64)` | 2 |
| 10 | `seekoff(int64, int, int)` | 3 |
| 11 | `seekpos(fpos, int)` | 2 |
| 12 | `setbuf(char*, int64)` | 2 |
| 13 | `sync()` | 0 |
| 14 | `imbue(const locale&)` | 1 |

`basic_ios<char>`'s vtable begins with its own destructor at slot 0 and then
repeats the `basic_streambuf` block from slot 6 onward, i.e. it is laid out
over `ios_base` + `basic_ios` + the streambuf base.

## What has to be built

1. **Data imports.** Recognise `??_7*` (and `?_BADOFF@std@@3_JB`, also data)
   and point the IAT slot at a guest-allocated table instead of a thunk.
2. **Synthesised vtables.** Fill each table with guest addresses of stubs, in
   the order above, and give every stub the right argument count so `esp`
   stays correct (thiscall: the callee pops).
3. **Constructors.** Set `[this] = <our table>` and zero only the members we
   understand; the game's own code writes the rest.
4. **The operators the game actually calls** — `operator<<` for `int`,
   `unsigned short`, `unsigned`, `uint64`, manipulators, `endl`, `setw`,
   `setstate`, `clear` — can then be implemented against those objects.

Until (1)–(3) exist, `rt.c` deliberately stops on the name rather than
zeroing an object it cannot make well-formed.
