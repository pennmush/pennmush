login mortal
run tests:
$god->command("\@config/set queue_loss=0");
my $before = $mortal->command("think money(me)"); $before =~ s/\s+//g;
$mortal->command("\@wait 300=think never");
my $pid = $mortal->command("think lpids(me,wait)"); $pid =~ s/\s+//g;
test("haltpid.1", $mortal, "\@halt/pid $pid", "pid $pid halted");
test("haltpid.2", $mortal, "think money(me)", "^$before\$");
test("haltpid.3", $mortal, "\@halt/pid $pid", "not a valid pid");
test("haltpid.3a", $mortal, "think lpids(me,wait)", "^\$");
# A running entry that halts its own pid must not be refunded twice
$mortal->command("\@wait 1=\@halt/pid \[v(pid)\]");
$pid = $mortal->command("think lpids(me,wait)"); $pid =~ s/\s+//g;
$mortal->command("&pid me=$pid");
sleep 3;
test("haltpid.3b", $mortal, "think money(me)", "^$before\$");
$god->command("\@config/set player_queue_limit=3");
foreach my $i (1..5) {
  $mortal->command("\@wait 300=think never");
  $pid = $mortal->command("think lpids(me,wait)"); $pid =~ s/\s+//g;
  $mortal->command("\@halt/pid $pid");
}
test("haltpid.4", $mortal, "\@wait 300=think one", "!Runaway");
test("haltpid.5", $mortal, "\@wait 300=think two", "!Runaway");
test("haltpid.6", $mortal, "think hasflag(me,halt)", "^0\$");
$mortal->command("\@halt me");
$god->command("\@config/set player_queue_limit=100");
