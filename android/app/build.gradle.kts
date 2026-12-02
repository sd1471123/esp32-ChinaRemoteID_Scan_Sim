import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
    id("org.jetbrains.kotlin.plugin.serialization")
}

// 版本号默认值，CI 可用 -PappVersion=2.2.1 -PappVersionCode=2020100 覆盖，
// 保证 tag（v2.2.1）与 APK 内部 versionName 一致——否则应用内更新会一直提示有新版。
// versionCode 必须与 CI 用同一个公式：(major*10000 + minor*100 + patch) * 100。
// 末尾乘 100 是为了越过历史包袱：早期有本地包手填过 20400，而原公式 2.0.x 最大只有 20099，
// 永远追不上，安装时一直报「已安装更高版本」。放大 100 倍后每个新版本都稳压旧包。
// 两边公式不一致的话，本地编的包和 Release 里的包会互相「版本降级」，覆盖安装被系统拒绝。
val appVersion = (project.findProperty("appVersion") as String?) ?: "2.2.1"
// versionCode 必须是正整数：非 tag 的 main 分支构建 CI 会传 0.0.0 → code 0，
// gradle 直接拒绝配置（android.defaultConfig.versionCode ... positive integer），
// 这里兜底抬到 1，只为让普通提交的流水线能编出 APK 做快速验证。
val appVersionCode = (
    (project.findProperty("appVersionCode") as String?)?.toIntOrNull()
        ?: appVersion.split(".").let { p ->
            ((p.getOrNull(0)?.toIntOrNull() ?: 0) * 10000 +
                (p.getOrNull(1)?.toIntOrNull() ?: 0) * 100 +
                (p.getOrNull(2)?.toIntOrNull() ?: 0)) * 100
        }
    ).coerceAtLeast(1)

// 高德 Android Key 不进仓库：优先 -PamapKey（CI 由 Secrets 注入），
// 其次 android/local.properties 里的 amap.key（本地开发），都没有就留空，
// 编出的 APK 只是没有底图，其余功能不受影响。
val localProps = Properties().apply {
    val f = rootProject.file("local.properties")
    if (f.exists()) f.inputStream().use { load(it) }
}
val amapKey: String = (project.findProperty("amapKey") as String?)
    ?: localProps.getProperty("amap.key")
    ?: ""

android {
    namespace = "com.crid.app"
    compileSdk = 35

    signingConfigs {
        // 固定签名：本地与 CI 共用同一把 key。
        // 应用内更新要覆盖安装，签名一变系统就会拒绝（INSTALL_FAILED_UPDATE_INCOMPATIBLE）。
        create("crid") {
            storeFile = rootProject.file("keystore/debug.keystore")
            storePassword = "android"
            keyAlias = "androiddebugkey"
            keyPassword = "android"
            // 同时写 v1(JAR) 与 v2 签名：只带 v2 时，部分 APK 检查工具
            // 会误报「未签名」；Android 7+ 实际用 v2，v1 用于兼容旧工具。
            enableV1Signing = true
            enableV2Signing = true
        }
    }

    defaultConfig {
        applicationId = "com.crid.app"
        minSdk = 26
        targetSdk = 35
        versionCode = appVersionCode
        versionName = appVersion
        manifestPlaceholders["AMAP_KEY"] = amapKey
    }

    buildTypes {
        debug {
            signingConfig = signingConfigs.getByName("crid")
        }
        release {
            signingConfig = signingConfigs.getByName("crid")
            isMinifyEnabled = false
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    buildFeatures {
        compose = true
    }

    packaging {
        resources {
            excludes += "/META-INF/{AL2.0,LGPL2.1}"
        }
    }
}

dependencies {
    implementation(platform("androidx.compose:compose-bom:2024.12.01"))
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-graphics")
    implementation("androidx.compose.ui:ui-tooling-preview")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.activity:activity-compose:1.9.3")
    implementation("androidx.lifecycle:lifecycle-runtime-compose:2.8.7")
    implementation("androidx.lifecycle:lifecycle-viewmodel-compose:2.8.7")
    implementation("androidx.core:core-ktx:1.15.0")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.9.0")
    implementation("org.jetbrains.kotlinx:kotlinx-serialization-json:1.7.3")
    implementation("com.squareup.okhttp3:okhttp:4.12.0")
    // 高德 Android 地图 SDK（官方 Maven Central 坐标，3D 地图含定位/搜索能力）
    implementation("com.amap.api:3dmap-location-search:10.1.200_loc6.4.9_sea9.7.4")
    debugImplementation("androidx.compose.ui:ui-tooling")
}
