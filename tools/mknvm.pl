#!/usr/bin/perl
#
# mknvm.pl - build the driver's NVM/config blob from lin_hsf.inf.
#
# This is the ProcessInfFile half of the original hsf_linstall.pl, with the
# /proc/pci probe removed: there is no PCI device here, so the vendor/device
# IDs are supplied on the command line instead of discovered.
#
# The driver opens this file by the hard-coded path "/root/test.dat"; kstubs.c
# redirects that under $HSFUSER_ROOT, so the output goes to
# <sandbox>/root/test.dat.
#
# usage: mknvm.pl <lin_hsf.inf> <inf2bin> <output.dat> [vendor] [device]

use strict;
use warnings;

my ($infFile, $inf2bin, $out, $vendorid, $deviceid) = @ARGV;
die "usage: $0 <inf> <inf2bin> <out> [vendor] [device]\n"
    unless $infFile && $inf2bin && $out;

$vendorid ||= '127A';   # Conexant, as in lin_hsf.inf
$deviceid ||= '2014';   # the Olitec PCI 56K V2 entry

my $tmp = "$out.tmp";

open(my $org, '<', $infFile) or die "Can't open '$infFile': $!\n";
open(my $new, '>', $tmp)     or die "Can't open '$tmp': $!\n";

print $new "HKR,ID,VENDOR,,\"$vendorid\"\n";
print $new "HKR,ID,DEVICE,,\"$deviceid\"\n";

my $line = '';
READ_INF_FILE:
while (!eof($org)) {
    $line .= <$org>;
    $line =~ s/;.*$//o;          # strip comments
    $line =~ s/\s*$//o;
    if ($line =~ /\\$/o) {       # line continuation
        chop $line;
        $line =~ s/\s*$//o;
        redo READ_INF_FILE;
    }
    $line = '', next if $line =~ /^\s*$/o;
    $line =~ s/^\s*//o;
    $line = '', next unless $line =~ /^HKR,(OEM|Country)/io;
    $line =~ s/\s*,\s*/,/go;
    print $new "$line\n";
    $line = '';
}
close($org);
close($new);

my $rc = system($inf2bin, $tmp, $out);
if ($rc != 0) {
    die "inf2bin failed (rc=$rc)\n";
}
unlink $tmp;

my $size = -s $out;
print "wrote $out ($size bytes)\n";
