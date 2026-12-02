set pagination off
set disable-randomization on
start
break qq_magic_napi_register
commands
silent
break *0x7fffed14b000+0x69227a6
commands
silent
printf "F739 len=%ld ", *(long*)($rsp+0x118)
set $p=*(void**)($rsp+0x110)
x/48bx $p
continue
end
break *0x7fffed14b000+0x69227c3
commands
silent
printf "F820 len=%ld ", *(long*)($rsp+0xf8)
set $p=*(void**)($rsp+0xf0)
x/32bx $p
continue
end
break *0x7fffed14b000+0x69227da
commands
silent
printf "FD72 len=%ld ", *(long*)($rsp+0xd8)
set $p=*(void**)($rsp+0xd0)
x/32bx $p
continue
end
continue
end
continue
