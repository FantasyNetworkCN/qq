set pagination off
set confirm off
set debuginfod enabled off
start
break time
commands
silent
return (long)1700000000
continue
end
break clock_gettime
commands
silent
set *(long*)$rsi = 1700000000
set *(long*)($rsi+8) = 0
return (int)0
continue
end
continue
