#!/bin/bash

CC=${CC:-gcc}

LANGUAGE="c"
[ "$CC" = "g++" ] && LANGUAGE="c++"

FLAGS="-D _GNU_SOURCE -Wall -Wextra -Werror -fsyntax-only -I include -x $LANGUAGE"

FAILED=0
for header in $(cd include && find cerver -name '*.h' | sort); do
	if ! echo "#include <$header>" | $CC $FLAGS - ; then
		echo "$header does not compile on its own with $CC"
		FAILED=1
	fi
done

# the umbrella header of HTTP has every part of it
if ! echo '#include <cerver/http/http.h>
int main (void) { return http_cerver_limiter_create (NULL, "limiter") || http_cerver_set_health_listener (NULL, NULL, 0)
	|| http_cerver_metric_counter (NULL, NULL, NULL, NULL, NULL); }' | $CC $FLAGS - ; then
	echo "cerver/http/http.h does not have the limiters, the health listener or the metrics with $CC"
	FAILED=1
fi

exit $FAILED
