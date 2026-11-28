#!/usr/bin/perl
# Turns a recorded assistant run into replay turns: the same tool calls in the same order, with the
# context ids replaced by "$model" and "$settings" so that a replay uses the ids of its own run, and
# the object's id by "$object" and its instance's by "$instance" when the run worked on one of each:
# ids differ from one start to the next.
#   perl record_to_replay.pl record.json > turns.json
use strict; use warnings;
use JSON::PP;
use Encode ();
open my $in, '<:raw', $ARGV[0] or die "$ARGV[0]: $!";
my $record = JSON::PP->new->utf8->decode(do { local $/; <$in> });
my (@turns, $calls, $answers);
for my $m (@{$record->{history}}) {
    my $role = $m->{role} // '';
    if ($role eq 'user') {
        my $text = ref $m->{content} eq 'ARRAY' ? join("\n", map { $_->{text} // '' } @{$m->{content}}) : ($m->{content} // '');
        # Tool results travel in user messages with some providers; a turn starts with the application context.
        next unless $text =~ /\[Application context for this message\]/;
        push @turns, { calls => ($calls = []), answers => ($answers = []) };
    } elsif ($role eq 'assistant' && $calls) {
        my @found = map { { name => $_->{function}{name}, arguments => JSON::PP->new->utf8->decode(Encode::encode('UTF-8', $_->{function}{arguments})) } } @{$m->{tool_calls} // []};
        push @found, map { { name => $_->{name}, arguments => $_->{input} } } grep { ($_->{type} // '') eq 'tool_use' } @{$m->{content}} if ref $m->{content} eq 'ARRAY';
        for my $call (@found) {
            my $a = $call->{arguments};
            $a->{context_id} = $call->{name} eq 'propose_settings' ? '$settings' : '$model' if ref $a eq 'HASH' && exists $a->{context_id};
            push @$calls, $call;
        }
    }
}
# One object throughout: the replay takes the first object on its own plate.
my %objects;
for my $call (map { @{$_->{calls}} } @turns) {
    $objects{$call->{arguments}{object_id}} = 1 if ref $call->{arguments} eq 'HASH' && length($call->{arguments}{object_id} // '');
}
if (keys %objects == 1) {
    for my $call (map { @{$_->{calls}} } @turns) {
        $call->{arguments}{object_id} = '$object' if ref $call->{arguments} eq 'HASH' && length($call->{arguments}{object_id} // '');
    }
}
# And one instance of it, which the operations on the object name.
my %instances;
my @named = grep { ref $_ eq 'HASH' && length($_->{instance_id} // '') }
            map { ref $_->{arguments} eq 'HASH' ? ($_->{arguments}, $_->{arguments}{parameters}) : () } map { @{$_->{calls}} } @turns;
$instances{$_->{instance_id}} = 1 for @named;
if (keys %instances == 1) {
    $_->{instance_id} = '$instance' for @named;
}
# The answers given to the cards, in order, by their place among the buttons.
my $turn = -1;
for my $e (@{$record->{events}}) {
    ++$turn if $e->{event} eq 'context_id_given' && $e->{with} eq 'the turn';
    push @{$turns[$turn < 0 ? 0 : $turn]{answers}}, $e->{choice} + 0 if $e->{event} eq 'answer';
}
print JSON::PP->new->utf8->canonical->pretty->encode(\@turns);
