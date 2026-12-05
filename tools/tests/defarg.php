<?php

function test($a, $b = 666) {
  echo $b, PHP_EOL;
}


test(1);
test(2);
test(3,null);  // BUG#1 Prints 4, null is ignored for a default arg
test();        // BUG#2 Prints no warnings

?>