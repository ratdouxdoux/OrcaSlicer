#!/usr/bin/perl
# Prints what a recorded run pointed at in the application's window: for each target whether it
# was found and highlighted, where the highlight was on the screen, and where the target is in
# words. A target that is not a setting gets a veil, a window of its own that pictures of the
# main window leave out: its line says what the system has for that window. The arrow that flies
# from the button to the target has a window of its own too: its line says how far it flew, how
# long that took, what each picture of it cost to draw, and what the system had for its window
# when it was half way.
#   perl summarize_pointing.pl record.json
use strict; use warnings;
use JSON::PP;
open my $in, '<:raw', $ARGV[0] or die "$ARGV[0]: $!";
my $record = JSON::PP->new->utf8->decode(do { local $/; <$in> });
binmode(STDOUT, ':utf8');
# What the system has for an overlay's window, in words.
sub window_facts {
    my ($w) = @_;
    return join(', ',
        ($w->{see_through} ? 'see-through' : 'NOT SEE-THROUGH'), ($w->{lets_clicks_through} ? 'lets clicks through' : 'TAKES CLICKS'),
        (exists $w->{takes_focus} ? ($w->{takes_focus} ? 'TAKES THE KEYBOARD' : 'never active') : ()),
        (exists $w->{topmost} ? ($w->{topmost} ? 'OVER EVERY APPLICATION' : 'not over other applications') : ()),
        (exists $w->{over_its_owner} ? ($w->{over_its_owner} ? "over its window ($w->{windows_between} between)" : 'NOT OVER ITS WINDOW') : ()));
}

for my $e (@{$record->{events}}) {
    my $kind = $e->{event} // '';
    if ($kind eq 'guide') {
        printf "GUIDE %s (%d steps)\n", $e->{title}, scalar @{$e->{steps}};
    } elsif ($kind eq 'pointed_at') {
        my $r = $e->{result};
        printf "  %-8s %-24s %s%s frame [%s]  %s\n", $e->{kind}, $e->{id} . ($e->{object_id} ? ' on ' . $e->{object_id} : ''),
            ($r->{found} ? 'found' : 'NOT FOUND'), (exists $r->{framed} && !$r->{framed} ? ', not framed' : ''),
            join(',', @{$e->{frame}}), ($r->{where} // $r->{message} // '');
        if (my $v = $e->{veil}) {
            printf "           veil: %s at [%s], colour %s at %s of 255, %s, mouse meets %s\n",
                ($v->{visible} ? 'visible' : 'NOT VISIBLE'), join(',', @{$v->{rect} // []}), join('/', @{$v->{colour} // []}), $v->{alpha} // '?',
                window_facts($v), $v->{mouse_meets} // '?';
        }
    } elsif ($kind eq 'arrow') {
        my $f = $e->{flight};
        my $w = $f->{window};
        printf "           arrow: %s, %d px from [%s] to [%s] in %d of %d ms (flight %d), %d pictures at %.2f ms each\n",
            ($f->{cut_short} ? ($f->{landed} ? 'landed, then cut short' : 'CUT SHORT IN FLIGHT') : 'flew and faded'),
            $f->{length}, join(',', @{$f->{from}}), join(',', @{$f->{tip}}),
            $f->{ms}, $f->{whole_ms}, $f->{flight_ms}, $f->{frames}, $f->{frame_ms};
        printf "                  half way: %s at [%s], %s, mouse meets %s\n",
            ($w->{visible} ? 'visible' : 'NOT VISIBLE'), join(',', @{$w->{rect} // []}), window_facts($w), $w->{mouse_meets} // '?' if $w;
    } elsif ($kind eq 'frame_at') {
        printf "           after the page painted: [%s]\n", join(',', @{$e->{frame}});
    }
}
