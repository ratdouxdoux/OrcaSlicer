#!/usr/bin/perl
# Prints the timeline of a recorded assistant run: every tool call, card, answer and message,
# which pieces of the project changed and when, and the assistant's replies.
#   perl summarize_run.pl record.json [full | brief]
# full prints texts unshortened and every project id; brief prints only what a run did and where
# it went wrong: failed calls, refused ids, cards and answers, the changes made, the slices and the
# last reply.
use strict; use warnings;
use JSON::PP;
binmode STDOUT, ':encoding(UTF-8)';
my ($file, $full) = @ARGV;
open my $in, '<:raw', $file or die "$file: $!";
my $record = JSON::PP->new->utf8->decode(do { local $/; <$in> });
sub clip { my ($text, $n) = @_; $text //= ''; $text =~ s/\s+/ /g; return length($text) > $n ? substr($text, 0, $n) . '...' : $text; }
my $json = JSON::PP->new->canonical;
if (($full // '') eq 'brief') {
    my @events = @{$record->{events}};
    my @tools  = grep { $_->{event} eq 'tool' } @events;
    my %count;
    $count{$_->{name}}++ for @tools;
    printf "%s: %d calls, %d failed, %ds (%s)\n", $record->{status}, scalar @tools, scalar(grep { $_->{failed} } @tools),
        (@events ? $events[-1]{at_s} : 0), join(', ', map { "$_ x$count{$_}" } sort keys %count);
    print "  finish error: $record->{finish_error}\n" if $record->{finish_error};
    for my $e (@events) {
        if ($e->{event} eq 'tool' && $e->{failed}) {
            my $what = $e->{name} eq 'propose_model_operation' ? "$e->{arguments}{operation} " . clip($json->encode($e->{arguments}{parameters}), 110) :
                       $e->{name} eq 'propose_settings' ? join(', ', map { "$_->{key}=" . (ref $_->{value} ? $json->encode($_->{value}) : $_->{value}) } @{$e->{arguments}{changes} // []}) :
                                                          clip($json->encode($e->{arguments}), 110);
            printf "  FAILED %s %s\n         -> %s\n", $e->{name}, $what, clip(ref $e->{result} ? $e->{result}{message} // $json->encode($e->{result}) : $e->{result}, 230);
        } elsif ($e->{event} eq 'tool' && $e->{name} eq 'propose_settings') {
            printf "  settings: %s\n", join(', ', map { "$_->{key}=" . (ref $_->{value} ? $json->encode($_->{value}) : $_->{value}) } @{$e->{arguments}{changes} // []});
        } elsif ($e->{event} eq 'tool' && $e->{name} eq 'propose_model_operation') {
            my $p = $e->{arguments}{parameters};
            printf "  model: %s %s\n", $e->{arguments}{operation}, clip($json->encode($p), 200);
        } elsif ($e->{event} eq 'old_context_id_verdict' && !$e->{accepted}) {
            print "  a model context id was REFUSED\n";
        } elsif ($e->{event} eq 'old_settings_id' && !$e->{accepted}) {
            print "  a settings context id was REFUSED\n";
        } elsif ($e->{event} eq 'context_id_refused') {
            printf "    pieces changed since the assistant last read or edited: %d%s\n", $e->{pieces}, join('', map { "\n      $_->{piece}" } @{$e->{changes}}[0 .. ($e->{pieces} > 6 ? 5 : $e->{pieces} - 1)]);
        } elsif ($e->{event} eq 'card') {
            printf "  CARD %s: %s\n       buttons: %s\n", $e->{title}, clip($e->{texts}[0], 260), join(' | ', @{$e->{buttons}});
        } elsif ($e->{event} eq 'answer') {
            print "  answer: $e->{button}\n";
        } elsif ($e->{event} eq 'message') {
            printf "  MESSAGE %s: %s\n", $e->{title}, clip($e->{text}, 260);
        } elsif ($e->{event} eq 'turn_end') {
            printf "  turn %d ended: %s\n", $e->{turn}, $e->{status};
        }
    }
    for my $plate (sort keys %{$record->{slices} // {}}) {
        my @line;
        for my $which (qw(first last)) {
            my $x = $record->{slices}{$plate}{$which};
            my $t = int($x->{estimated_time_seconds} // 0);
            push @line, sprintf('%s %dh %02dm, %s mm3, %s mm high', $which, int($t / 3600), int($t % 3600 / 60), $x->{filament_volume_mm3} // '?', $x->{printed_height_mm} // '?');
        }
        print "  slices: ", join('; ', @line), "\n";
    }
    my @said;
    for my $m (@{$record->{history}}) {
        next unless ($m->{role} // '') eq 'assistant';
        my $text = ref $m->{content} eq 'ARRAY' ? join("\n", map { $_->{text} // () } grep { ($_->{type} // '') eq 'text' } @{$m->{content}}) : ($m->{content} // '');
        push @said, $text if $text =~ /\S/;
    }
    printf "  last reply: %s\n", clip($said[-1], 750) if @said;
    exit 0;
}
printf "status %s, provider %s, model %s\n", $record->{status}, $record->{provider}, $record->{model};
print "finish error: $record->{finish_error}\n" if $record->{finish_error};
print "project saved: " . ($record->{project_saved} ? 'yes' : 'no') . "\n" if exists $record->{project_saved};
my ($tools, $failed) = (0, 0);
for my $e (@{$record->{events}}) {
    my $at = sprintf '%4ds', $e->{at_s};
    if ($e->{event} eq 'tool') {
        ++$tools; ++$failed if $e->{failed};
        my $args = $json->encode($e->{arguments});
        if ($e->{name} eq 'propose_model_operation') {
            my $a = $e->{arguments};
            $args = "$a->{operation} " . $json->encode($a->{parameters});
        } elsif ($e->{name} eq 'propose_settings') {
            $args = join ', ', map { "$_->{key}=$_->{value}" } @{$e->{arguments}{changes} // []};
        }
        printf "%s  %s %s  %s\n", $at, ($e->{failed} ? 'FAIL' : 'tool'), $e->{name}, clip($args, $full ? 2000 : 150);
        printf "         -> %s\n", clip($json->encode($e->{result}), $full ? 2000 : 260) if $e->{failed} && $e->{result};
    } elsif ($e->{event} eq 'project_changed') {
        printf "%s  project changed %s: %d piece(s), project now %s\n", $at, $e->{when}, $e->{pieces}, substr($e->{project} // '?', 0, 8);
        my $shown = 0;
        for my $c (@{$e->{changes}}) {
            last if ++$shown > ($full ? 40 : 8);
            printf "           %s: %s -> %s\n", $c->{piece}, clip($c->{before} // '(none)', 50), clip($c->{after} // '(none)', 50);
        }
    } elsif ($e->{event} eq 'card') {
        printf "%s  CARD %s\n", $at, $e->{title};
        printf "           %s\n", clip($_, $full ? 2000 : 400) for @{$e->{texts}};
        printf "           buttons: %s\n", join ' | ', @{$e->{buttons}};
    } elsif ($e->{event} eq 'answer') {
        printf "%s  answer: %s\n", $at, $e->{button};
    } elsif ($e->{event} eq 'message') {
        printf "%s  MESSAGE %s: %s\n", $at, $e->{title}, clip($e->{text}, $full ? 2000 : 300);
    } elsif ($e->{event} eq 'old_context_id') {
        printf "%s  id not current: sent %s, current %s (again %s), project %s (again %s), held for project %s: %s\n", $at,
            (map { substr($e->{$_} // '?', 0, 8) } qw(sent current current_again project project_again held_for_project)),
            join(' ', map { substr($_, 0, 8) } @{$e->{held} // []});
    } elsif ($e->{event} eq 'old_context_id_verdict') {
        printf "%s  the old id was %s\n", $at, $e->{accepted} ? 'accepted' : 'REFUSED';
    } elsif ($e->{event} eq 'context_id_given') {
        printf "%s  context id %s given with %s, project %s\n", $at, substr($e->{id}, 0, 8), $e->{with}, substr($e->{project}, 0, 8);
    } elsif ($e->{event} eq 'id') {
        printf "%s      id at %-18s %s %s\n", $at, $e->{where}, ($e->{selection} ? 'with selection' : 'project       '), substr($e->{id}, 0, 8) if $full;
    } elsif ($e->{event} eq 'own_edit') {
        printf "%s  own edit left project %s\n", $at, substr($e->{project}, 0, 8);
    } elsif ($e->{event} eq 'turn_end') {
        printf "%s  turn %d ended: %s\n", $at, $e->{turn}, $e->{status};
    }
}
print "tools: $tools, failed: $failed\n";
# The assistant's own words, turn by turn.
for my $m (@{$record->{history}}) {
    next unless ($m->{role} // '') eq 'assistant';
    my $text = ref $m->{content} eq 'ARRAY' ? join("\n", map { $_->{text} // () } grep { ($_->{type} // '') eq 'text' } @{$m->{content}}) : ($m->{content} // '');
    next unless $text =~ /\S/;
    print "--- assistant ---\n", ($full ? $text : clip($text, 900)), "\n";
}
for my $plate (sort keys %{$record->{slices} // {}}) {
    my $s = $record->{slices}{$plate};
    for my $which (qw(first last)) {
        my $x = $s->{$which};
        my $t = int($x->{estimated_time_seconds} // 0);
        printf "slice %s of plate %s: %dh %02dm %02ds, %s mm3 filament, %s layers, printed height %s mm\n", $which, $plate,
            int($t / 3600), int($t % 3600 / 60), $t % 60, $x->{filament_volume_mm3} // '?', $x->{estimated_layer_count} // '?', $x->{printed_height_mm} // '?';
    }
}
