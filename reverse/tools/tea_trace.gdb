set pagination off
set disable-randomization on
start
break qq_magic_napi_register
commands
silent
python
import gdb
out=gdb.execute("info proc mappings",to_string=True)
base=None
for l in out.splitlines():
    if 'wrapper.node' in l and 'r--p' in l:
        base=int(l.split()[0],16); break
gdb.execute("break *%d"%(base+0x35916e0))
gdb.execute("commands\nsilent\nset $sgn=1\ncontinue\nend")
for off in [0x4f5b390,0x50e66ce,0x65bc940,0x675e93c,0x68a905d]:
    gdb.execute("break *%d"%(base+off))
    gdb.execute("commands\nsilent\nif $sgn==1\nprintf \"TEA %x\\n\", %d\nend\ncontinue\nend"%off)
end
continue
end
set $sgn=0
continue
