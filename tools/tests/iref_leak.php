<?php

class Victim {

  public $sName;

  public function __construct($sName) {
    $this->sName = $sName;
  }

  public function publicMethod() {
    return 'public';
  }

  private function privateMethod() {
    return 'private';
  }

  protected function protectedMethod() {
    return 'protected';
  }

  public function __destruct() {
    echo '  destruct '.$this->sName.PHP_EOL;
  }
}

function runCase($sName, $sMethod, $nCalls) {
  echo 'case '.$sName.': '.$nCalls.' x '.$sMethod.'()'.PHP_EOL;
  $oVictim = new Victim($sName);
  for ($i = 0; $i < $nCalls; $i++) {
    try {
      $oVictim->$sMethod();
    } catch (Throwable $e) {
      /* access violation may be reported as an exception: ignore */
    }
  }
  echo '  unset '.$sName.PHP_EOL;
  unset($oVictim);
  echo '  after unset '.$sName.PHP_EOL;
}

/* Control: must pass even before the fix */
runCase('public',    'publicMethod',    3);

/* These leak before the fix: "destruct" appears only at the end of the script */
runCase('private',   'privateMethod',   1);
runCase('protected', 'protectedMethod', 1);
runCase('private10', 'privateMethod',   10);

echo 'end of script'.PHP_EOL;

?>