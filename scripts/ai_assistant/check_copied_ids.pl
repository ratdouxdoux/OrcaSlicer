#!/usr/bin/perl
# Checks, in recorded assistant runs, every context id the model sent against the ids it had been
# given, and reports the ones it did not copy exactly.
#   perl check_copied_ids.pl record.json [record.json ...]
use strict; use warnings;
use JSON::PP;
my ($runs, $calls, $bad_runs, $bad_calls) = (0, 0, 0, 0);
for my $file (@ARGV) {
    open my $in, '<:raw', $file or next;
    my $record = eval { JSON::PP->new->utf8->decode(do { local $/; <$in> }) } or next;
    my (%given, @sent);
    for my $m (@{$record->{history}}) {
        if (($m->{role} // '') eq 'assistant') {
            for my $call (@{$m->{tool_calls} // []}) {
                push @sent, $1 if ($call->{function}{arguments} // '') =~ /"context_id"\s*:\s*"([0-9a-fA-F]{6,})"/;
            }
            if (ref $m->{content} eq 'ARRAY') {
                for my $part (@{$m->{content}}) {
                    push @sent, $part->{input}{context_id} if ($part->{type} // '') eq 'tool_use' && ref $part->{input} eq 'HASH' && $part->{input}{context_id};
                }
            }
        } else {
            # Everything the model was shown: turn messages and tool results, whatever their nesting.
            my $text = JSON::PP->new->canonical->encode($m);
            $given{$1} = 1 while $text =~ /([0-9a-f]{12,64})/g;
        }
    }
    next unless @sent;
    ++$runs; $calls += @sent;
    my @wrong = grep { !$given{$_} } @sent;
    next unless @wrong;
    ++$bad_runs; $bad_calls += @wrong;
    my %seen;
    for my $id (grep { !$seen{$_}++ } @wrong) {
        # The id it was meant to be: the given one with the most characters in the same place.
        my ($best, $same) = ('', -1);
        for my $candidate (grep { length($_) == length($id) } keys %given) {
            my $n = grep { substr($candidate, $_, 1) eq substr($id, $_, 1) } 0 .. length($id) - 1;
            ($best, $same) = ($candidate, $n) if $n > $same;
        }
        my $times = grep { $_ eq $id } @wrong;
        printf "%s: sent %d time(s), %d of %d characters as given\n   sent   %s\n   given  %s\n", $file, $times, $same, length($id), $id, $best;
    }
}
printf "%d run(s) with model or settings edits, %d id(s) sent; %d id(s) in %d run(s) were not copied exactly\n", $runs, $calls, $bad_calls, $bad_runs;
