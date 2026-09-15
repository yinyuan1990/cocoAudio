<template>
  <div>
    <div class="page-title">App 更新</div>

    <el-radio-group v-model="platform" class="mb" size="large">
      <el-radio-button value="android">Android</el-radio-button>
      <el-radio-button value="ios">iOS</el-radio-button>
    </el-radio-group>

    <el-alert v-if="isAndroid" type="info" :closable="false" show-icon class="mb">
      <template #title>Android 怎么用</template>
      ① 先在 Android Studio 里把 <code>build.gradle.kts</code> 的 <b>versionCode 加 1</b>（整数）并打出 APK；②
      在右边上传 APK（下载地址会自动填好）；③ 填「最新版本号」= 刚打包的 versionCode、版本名、更新说明；④
      勾「强制所有旧版本更新」或填「最低允许版本号」；⑤ 点发布。手机 App 每次连上服务器时会收到提示，低于最低允许版本的会被锁住，App 内直接下载安装。
    </el-alert>
    <el-alert v-else type="info" :closable="false" show-icon class="mb">
      <template #title>iOS 怎么用</template>
      ① Xcode 里把 <b>Build 号（CURRENT_PROJECT_VERSION）加 1</b>（整数），Version 顺手改；② 上传到 TestFlight / App Store（或企业签分发）；③
      「最新版本号」填这个 Build 号，「下载地址」填 App Store 链接 / TestFlight 邀请链接 / 企业签 <code>itms-services://</code> 链接；④ 勾强制或填最低允许版本号；⑤ 发布。
      iPhone 上会弹窗，点「去更新」跳到这个链接；iOS 不能像安卓那样 App 内装包。
    </el-alert>

    <el-row :gutter="16">
      <el-col :xs="24" :lg="isAndroid ? 14 : 24">
        <el-card shadow="never">
          <template #header><div class="card-head"><span>{{ platLabel }} 版本发布</span>
            <el-tag v-if="current" type="success" effect="light">已发布：{{ current.versionName }}（{{ current.versionCode }}）{{ forceLabel(current) }}</el-tag>
            <el-tag v-else type="info" effect="light">尚未发布</el-tag>
          </div></template>

          <el-form :model="form" label-width="130px" label-position="left">
            <el-form-item label="最新版本号" required>
              <el-input-number v-model="form.versionCode" :min="1" :step="1" step-strictly controls-position="right" style="width: 160px" />
              <span class="hint" v-if="isAndroid">= build.gradle.kts 里的 versionCode（整数，每发一版 +1）。手机 App 比这个小就提示更新</span>
              <span class="hint" v-else>= Xcode 的 Build 号 CURRENT_PROJECT_VERSION（整数，每发一版 +1）。iPhone App 比这个小就提示更新</span>
            </el-form-item>
            <el-form-item label="版本名">
              <el-input v-model="form.versionName" :placeholder="isAndroid ? '给人看的，如 1.2' : '给人看的，如 1.1（Xcode 的 Version）'" style="width: 160px" />
            </el-form-item>
            <el-form-item label="强制更新">
              <el-checkbox v-model="forceAll">强制所有旧版本更新（低于最新版本号的一律锁住）</el-checkbox>
            </el-form-item>
            <el-form-item v-if="!forceAll" label="最低允许版本号">
              <el-input-number v-model="form.minVersionCode" :min="0" :max="form.versionCode || 1" :step="1" step-strictly controls-position="right" style="width: 160px" />
              <span class="hint">低于这个版本号的 App 强制更新，其余只是可选提示；填 0 = 都不强制</span>
            </el-form-item>
            <el-form-item :label="isAndroid ? '下载地址' : '更新链接'" required>
              <el-input v-model="form.url" :placeholder="isAndroid ? '上传 APK 后自动填入，也可以手填别处托管的 http 链接' : 'https://apps.apple.com/… 或 TestFlight 链接 或 itms-services://…'" />
            </el-form-item>
            <el-form-item label="更新说明">
              <el-input v-model="form.notes" type="textarea" :rows="3" placeholder="显示在手机的更新弹窗里，如：新增电池电量显示；修复连点呼叫问题" />
            </el-form-item>
            <el-form-item>
              <el-button type="primary" :loading="saving" @click="publish">发布 / 保存</el-button>
              <el-button :disabled="!current" @click="clearRelease">撤销发布（不再提示更新）</el-button>
              <el-button link type="primary" @click="preview">预览接口返回</el-button>
            </el-form-item>
          </el-form>

          <div v-if="current" class="current">
            <div>当前生效：版本 <b>{{ current.versionName }}</b>（{{ current.versionCode }}），{{ forceLabel(current) }}，发布于 {{ fmt(current.updatedAt) }}</div>
            <div class="mono">{{ current.url }}</div>
          </div>
        </el-card>

        <el-card shadow="never" class="mt">
          <template #header><span>当前在线的 App</span></template>
          <el-table :data="online" size="small" empty-text="现在没有 App 连着">
            <el-table-column prop="platform" label="平台" width="100" />
            <el-table-column prop="version" label="版本名" width="120"><template #default="{ row }">{{ row.version || '-' }}</template></el-table-column>
            <el-table-column label="版本号" width="120"><template #default="{ row }">{{ row.version_code ?? '-' }}</template></el-table-column>
            <el-table-column label="状态">
              <template #default="{ row }">
                <el-tag v-if="!cfg[row.platform]" type="info" size="small">该平台未发布</el-tag>
                <el-tag v-else-if="row.version_code == null" type="warning" size="small">旧版 App，收不到提示，需手动装一次</el-tag>
                <el-tag v-else-if="row.version_code < cfg[row.platform].minVersionCode" type="danger" size="small">被强制更新</el-tag>
                <el-tag v-else-if="row.version_code < cfg[row.platform].versionCode" type="warning" size="small">可选更新</el-tag>
                <el-tag v-else type="success" size="small">已是最新</el-tag>
              </template>
            </el-table-column>
          </el-table>
        </el-card>
      </el-col>

      <el-col v-if="isAndroid" :xs="24" :lg="10">
        <el-card shadow="never">
          <template #header><span>APK 文件</span></template>
          <el-upload drag :auto-upload="false" :show-file-list="false" accept=".apk" :on-change="onPick" :disabled="uploading">
            <el-icon class="el-icon--upload"><UploadFilled /></el-icon>
            <div class="el-upload__text">把 .apk 拖到这里，或 <em>点击选择</em></div>
            <template #tip><div class="el-upload__tip">上传完成后会自动把下载地址填到左边表单</div></template>
          </el-upload>
          <div v-if="uploading" class="progress">
            <el-progress :percentage="uploadPct" :stroke-width="10" />
            <div class="hint">正在上传 {{ uploadingName }} …</div>
          </div>

          <el-table :data="apks" size="small" class="mt" empty-text="还没有上传过 APK">
            <el-table-column label="文件" min-width="160">
              <template #default="{ row }"><span class="mono small">{{ row.name }}</span></template>
            </el-table-column>
            <el-table-column label="大小" width="90"><template #default="{ row }">{{ mb(row.size) }}</template></el-table-column>
            <el-table-column label="上传时间" width="150"><template #default="{ row }">{{ fmt(row.mtime) }}</template></el-table-column>
            <el-table-column label="操作" width="150">
              <template #default="{ row }">
                <el-button size="small" link type="primary" @click="useApk(row)">填入地址</el-button>
                <el-button size="small" link type="danger" @click="removeApk(row)">删除</el-button>
              </template>
            </el-table-column>
          </el-table>
        </el-card>
      </el-col>
    </el-row>
  </div>
</template>

<script setup>
import { ref, reactive, computed, onMounted, watch } from 'vue'
import { ElMessage, ElMessageBox } from 'element-plus'
import { getAppUpdate, saveAppUpdate, clearAppUpdate, listApk, deleteApk, uploadApk } from '@/api/admin'

const platform = ref('android')
const isAndroid = computed(() => platform.value === 'android')
const platLabel = computed(() => isAndroid.value ? 'Android' : 'iOS')
const cfg = ref({ android: null, ios: null })        // 两个平台的已发布配置
const current = computed(() => cfg.value[platform.value] || null)
const online = ref([])
const apks = ref([])
const saving = ref(false)
const uploading = ref(false)
const uploadPct = ref(0)
const uploadingName = ref('')
const form = reactive({ versionCode: 1, versionName: '', minVersionCode: 0, url: '', notes: '', size: null })
// 勾选 = 最低允许版本号跟最新版本号一样（所有旧版都锁）
const forceAll = ref(true)

const effectiveMin = computed(() => forceAll.value ? form.versionCode : Math.min(form.minVersionCode || 0, form.versionCode || 0))

function forceLabel(c) {
  if (!c) return ''
  if (c.minVersionCode >= c.versionCode) return '强制所有旧版本更新'
  if (c.minVersionCode > 0) return `低于 ${c.minVersionCode} 强制更新`
  return '可选更新'
}
function fmt(ts) { return ts ? new Date(ts).toLocaleString() : '-' }
function mb(n) { return n ? (n / 1048576).toFixed(1) + ' MB' : '-' }

// 切平台时把表单换成该平台的已发布内容（没发布过就清空）
function fillForm() {
  const c = current.value
  if (c) {
    Object.assign(form, { versionCode: c.versionCode, versionName: c.versionName, minVersionCode: c.minVersionCode, url: c.url, notes: c.notes || '', size: c.size || null })
    forceAll.value = c.minVersionCode >= c.versionCode
  } else {
    Object.assign(form, { versionCode: 1, versionName: '', minVersionCode: 0, url: '', notes: '', size: null })
    forceAll.value = true
  }
}
watch(platform, fillForm)

async function load() {
  try {
    const r = await getAppUpdate()
    cfg.value = { android: r.config?.android || null, ios: r.config?.ios || null }
    online.value = r.online || []
    fillForm()
  } catch (e) {}
  try { apks.value = await listApk() } catch (e) {}
}

async function publish() {
  if (!form.versionCode || form.versionCode < 1) return ElMessage.warning('请填最新版本号（正整数）')
  const okUrl = isAndroid.value ? /^https?:\/\//.test(form.url || '') : /^(https?|itms-services):\/\//.test(form.url || '')
  if (!okUrl) return ElMessage.warning(isAndroid.value ? '请先上传 APK 或填一个 http 下载地址' : '请填 App Store / TestFlight / itms-services 链接')
  saving.value = true
  try {
    const r = await saveAppUpdate({ platform: platform.value, versionCode: form.versionCode, versionName: form.versionName, minVersionCode: effectiveMin.value, url: form.url, notes: form.notes, size: isAndroid.value ? form.size : null })
    if (r.ok) { ElMessage.success(`已发布${r.pushed ? `，并已推送给 ${r.pushed} 个在线 App` : ''}`); await load() }
    else ElMessage.error(r.error || '保存失败')
  } catch (e) {} finally { saving.value = false }
}

async function clearRelease() {
  await ElMessageBox.confirm(`撤销后 ${platLabel.value} App 不会再收到更新提示。确定？`, '撤销发布', { type: 'warning' }).catch(() => { throw 0 }).then(async () => {
    await clearAppUpdate(platform.value); ElMessage.success('已撤销'); await load()
  }).catch(() => {})
}

function preview() {
  const code = Math.max((form.versionCode || 1) - 1, 0)
  window.open(`${location.origin}/app/update?platform=${platform.value}&version_code=${code}`, '_blank')
}

async function onPick(uploadFile) {
  const file = uploadFile.raw
  if (!file) return
  if (!file.name.toLowerCase().endsWith('.apk')) return ElMessage.warning('只能上传 .apk 文件')
  uploading.value = true; uploadPct.value = 0; uploadingName.value = file.name
  try {
    const r = await uploadApk(file, e => { if (e.total) uploadPct.value = Math.round(e.loaded * 100 / e.total) })
    if (r.ok) { form.url = r.url; form.size = r.size; ElMessage.success(`上传成功，下载地址已填入（${mb(r.size)}）`); apks.value = await listApk() }
    else ElMessage.error(r.error || '上传失败')
  } catch (e) {} finally { uploading.value = false }
}
function useApk(row) { form.url = row.url; form.size = row.size; ElMessage.success('已填入下载地址') }
async function removeApk(row) {
  await ElMessageBox.confirm(`删除 ${row.name}？若它正是当前发布的下载地址，手机会下载失败。`, '删除 APK', { type: 'warning' }).catch(() => { throw 0 }).then(async () => {
    await deleteApk(row.name); ElMessage.success('已删除'); apks.value = await listApk()
  }).catch(() => {})
}

onMounted(load)
</script>

<style lang="scss" scoped>
.mb { margin-bottom: 16px; }
.mt { margin-top: 16px; }
.card-head { display: flex; justify-content: space-between; align-items: center; }
.hint { color: #909399; font-size: 12px; margin-left: 10px; }
.current { margin-top: 8px; padding: 10px 12px; background: #f5f7fa; border-radius: 8px; font-size: 13px; color: #606266; line-height: 1.8; }
.mono { font-family: 'SF Mono', Consolas, monospace; word-break: break-all; }
.small { font-size: 12px; }
.progress { margin-top: 12px; }
code { background: #f0f2f5; padding: 1px 5px; border-radius: 4px; }
</style>
