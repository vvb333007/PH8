<?php

$a = null;

class Res {

  function __destruct() {
    global $a;
    echo '__destruct', PHP_EOL;
    $a = $this;
  }
}



$b = new Res;
unset($b);

?>