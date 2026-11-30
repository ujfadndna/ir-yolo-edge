connect -url tcp:127.0.0.1:3121
targets -set 1
foreach a {0xF8007014 0xF8008014 0xF8000900} {
    if {[catch {set v [mrd -value -force $a 1]} e]} { puts [format "%s READ_FAILED: %s" $a $e] } else { puts [format "%s = 0x%08x" $a [lindex $v 0]] }
}
exit
