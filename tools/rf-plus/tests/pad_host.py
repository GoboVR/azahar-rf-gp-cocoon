"""Run the production Kotlin input/settings models on a JVM without the Android JNI library."""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
APP = ROOT / 'src/android/app/src/main/java/org/citra/citra_emu'
FEATURE = APP / 'features'
MODEL = FEATURE / 'settings/model'
TEST = Path(__file__).resolve().parent

def main(gradle):
    lib = Path(gradle).resolve() / 'lib'
    model = [MODEL / (k + '.kt') for k in ('AbstractSetting', 'CitraSettings', 'StringSetting',
             'BooleanSetting', 'InputMappingSetting', 'IntListSetting')]
    files = [FEATURE / 'input' / (k + '.kt') for k in ('Input', 'InputMappingManager', 'Hotkey',
             'PadRules', 'PadProfile', 'QuickStateKeys', 'GamepadEventHandler', 'StickDpadSwap')] + model
    keys = sorted(set(re.findall(r'SettingKeys\.(\w+)\(\)', '\n'.join(
        f.read_text(encoding='utf-8') for f in model))))
    native = (APP / 'NativeLibrary.kt').read_text(encoding='utf-8')
    buttons = re.search(r'object ButtonType \{.*?\n    \}', native, re.S).group()
    with tempfile.TemporaryDirectory() as temp:
        base = Path(temp)
        package = 'package org.citra.citra_emu'
        stubs = {
            'Keys': package + '.features.settings\nobject SettingKeys {\n' +
                ''.join(f'fun {k}() = "{k}"\n' for k in keys) + '}',
            'Native': package + '\nobject NativeLibrary {\n' + buttons +
                '\nfun addDefaultSetting(k:String, v:String) {}\n}',
            'Unused': package + '.features.settings.model\n' +
                'object IntSetting { fun values() = emptyArray<AbstractSetting<Int>>() }\n' +
                'object FloatSetting { fun values() = emptyArray<AbstractSetting<Float>>() }',
            'Names': package + '.features.input\nobject GamepadHelper {\n' +
                'fun getButtonName(k:Int) = k.toString()\nfun getAxisName(a:Int,d:Int?) = "$a$d"\n}'
        }
        stubs.update({
            'Context': 'package android.content\nclass Context { fun getString(i:Int) = i.toString() }',
            'Os': '''package android.os
object Looper { fun getMainLooper() = Looper }
class Handler(l:Looper) {
    fun postDelayed(task:Runnable,delay:Long) {}
    fun removeCallbacks(task:Runnable) {}
}''',
            'View': '''package android.view
class Range(val axis:Int)
class Device(val descriptor:String="pad", val motionRanges:List<Range> = listOf(Range(15)))
class KeyEvent(val keyCode:Int, val deviceId:Int=1, val repeatCount:Int=0,
               val scanCode:Int=0, val device:Device?=Device())
class MotionEvent(val deviceId:Int, val x:Float, val actionMasked:Int=2, val device:Device?=Device(), val y:Float=x) {
    companion object { const val ACTION_CANCEL=3 }
    fun getAxisValue(a:Int) = if (a==1) y else x
}''',
            'Toast': '''package android.widget
object Toast { val LENGTH_SHORT=1; fun makeText(c:Any,t:Any,i:Int)=Toast; fun show(){} }''',
            'Screen': package + '.display\nclass ScreenAdjustmentUtil { fun swapScreen(){}; fun cycleLayouts(){} }',
            'R': package + '''
object R { object string {
    val gp_quick_disabled=5; val saving=1; val state_busy=2; val left_stick_dpad_swapped_toast=3; val left_stick_dpad_normal_toast=4
} }''',
            'Save': package + '.features.settings.utils\nobject SettingsFile { fun saveSetting(a:Any,b:Any){} }',
            'Helpers': package + '''.utils
object EmulationLifecycleUtil { fun closeGame(){}; fun pauseOrResume(){} }
object Log { fun debug(s:String){} }
object TurboHelper { fun toggleTurbo(a:Boolean){}; fun setTurboEnabled(a:Boolean,b:Boolean){} }'''
        })
        stubs['Native'] = stubs['Native'][:-1] + '''
object ButtonState { const val PRESSED=1; const val RELEASED=0 }
val events = mutableListOf<Int>()
var lastX = 0f
fun onGamePadEvent(desc:String,b:Int,s:Int):Boolean {
    events.add(if(s==1) b else -b)
    return true
}
fun onGamePadMoveEvent(d:String,j:Int,x:Float,y:Float):Boolean {
    lastX=x
    events.add(if(x==0f && y==0f) -j else j)
    return true
}
const val QUICKSAVE_SLOT=0
fun saveState(s:Int,t:Long):Boolean { events.add(9900+s); return true }
fun requestQuickLoad(){ events.add(9901) }
}'''
        helper = (FEATURE / 'input/GamepadHelper.kt').read_text(encoding='utf-8')
        components = helper[helper.index('    data class JoystickComponent'):helper.index('    val buttonKeys =')]
        stubs['Names'] = (stubs['Names'][:-1] +
                          components.replace('NativeLibrary.', 'org.citra.citra_emu.NativeLibrary.') +
                          'fun scaleAxis(dev:Any,axis:Int,value:Float)=value\n}')
        for name, stub in stubs.items():
            p = base / (name + '.kt')
            p.write_text(stub, encoding='utf-8')
            files.append(p)
        jar = base / 'tests.jar'
        files.extend([TEST / 'PadRulesTest.kt', TEST / 'PadProfileTest.kt', TEST / 'PadHandlerTest.kt'])
        std = next(lib.glob('kotlin-stdlib-[0-9]*.jar'))
        subprocess.run(['java', '-cp', lib / '*', 'org.jetbrains.kotlin.cli.jvm.K2JVMCompiler',
                        '-no-stdlib', '-no-reflect', '-cp', std, *files, '-d', jar], check=True)
        import os
        for name in ('PadRulesTestKt', 'PadProfileTestKt', 'PadHandlerTestKt'):
            subprocess.run(['java', '-cp', os.pathsep.join([str(std), str(jar)]),
                            'org.citra.citra_emu.features.input.' + name], check=True)

if __name__ == '__main__':
    main(sys.argv[1])
