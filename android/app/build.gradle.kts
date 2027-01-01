plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

// 版本号唯一真相源：仓库根目录 VERSION（SemVer 2.0.0：<major>.<minor>.<patch>[-beta.<N>]）。
// versionCode 与版本名独立、严格单调：major*1e9 + minor*1e7 + patch*1e4 + (稳定版 9999 / beta 序号 N)。
// 例：0.1.1-beta.1 => 10010001；0.1.1 => 10019999；0.1.2-beta.1 => 10020001。
val birVersionName: String = rootProject.file("../VERSION").readText().trim()
val birVersionMatch = Regex("""^(\d+)\.(\d+)\.(\d+)(?:-beta\.(\d+))?$""").matchEntire(birVersionName)
    ?: error("VERSION must follow SemVer <major>.<minor>.<patch>[-beta.<N>], got: $birVersionName")
val birMajor = birVersionMatch.groupValues[1].toInt()
val birMinor = birVersionMatch.groupValues[2].toInt()
val birPatch = birVersionMatch.groupValues[3].toInt()
val birBeta = birVersionMatch.groupValues[4].takeIf { it.isNotEmpty() }?.toInt()
require(birBeta == null || birBeta in 1..9998) { "beta number must be 1..9998, got: $birVersionName" }
val birVersionCode: Int =
    birMajor * 1_000_000_000 + birMinor * 10_000_000 + birPatch * 10_000 + (birBeta ?: 9999)

// Private Berry Android release key (backup: private repo miuiadmin/berry-android-signing).
val releaseKeystore: File? = run {
    val home = System.getProperty("user.home") ?: ""
    listOfNotNull(
        System.getenv("BERRY_KEYSTORE"),
        System.getenv("BERRY_KEYSTORE_PATH"),
        if (home.isNotBlank()) File(home, ".berry-keys/berry-android/berry-release.p12").absolutePath else null,
    ).map { File(it.replaceFirst(Regex("^~"), home)) }.firstOrNull { it.isFile }
}
val releaseStorePassword: String? = System.getenv("BERRY_KEYSTORE_PASSWORD")
    ?: releaseKeystore?.parentFile?.let { File(it, "password.txt") }?.takeIf { it.isFile }?.readText()?.trim()
val releaseKeyAlias: String = System.getenv("BERRY_KEY_ALIAS") ?: "berry-release"
val releaseKeyPassword: String? = System.getenv("BERRY_KEY_PASSWORD") ?: releaseStorePassword

android {
    namespace = "com.berry.iparuntime"
    compileSdk = 36

    defaultConfig {
        applicationId = "com.berry.ipa.runtime"
        minSdk = 31
        targetSdk = 36
        versionCode = birVersionCode
        versionName = birVersionName

        ndk { abiFilters += "arm64-v8a" }

        externalNativeBuild {
            cmake {
                arguments += listOf(
                    "-DBIR_BUILD_CLI=OFF",
                    "-DBIR_BUILD_TESTS=OFF",
                    "-DBIR_BUILD_ANDROID_JNI=ON",
                )
            }
        }
    }

    // 永久发布签名密钥（android/app/keystore/berry-release.p12，指纹见 android/app/keystore/berry-release.sha256 与 docs/versioning.md）。
    // 所有构建（debug / release）统一使用同一把永久密钥，保证应用内更新可覆盖安装且签名指纹跨版本稳定。
    signingConfigs {
        if (releaseKeystore != null && releaseStorePassword != null) {
            create("release") {
                storeFile = releaseKeystore
                storeType = "PKCS12"
                storePassword = releaseStorePassword
                keyAlias = releaseKeyAlias
                keyPassword = releaseKeyPassword
                enableV1Signing = true
                enableV2Signing = true
            }
        }
    }

    buildTypes {
        debug {
            signingConfigs.findByName("release")?.let { signingConfig = it }
        }
        release {
            isMinifyEnabled = false
            signingConfigs.findByName("release")?.let { signingConfig = it }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("../../CMakeLists.txt")
            version = "3.22.1"
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_21
        targetCompatibility = JavaVersion.VERSION_21
    }
    kotlinOptions { jvmTarget = "21" }

    buildFeatures { compose = true }
}

dependencies {
    implementation(platform("androidx.compose:compose-bom:2025.08.00"))
    implementation("androidx.activity:activity-compose:1.10.1")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-tooling-preview")
    implementation("androidx.core:core-ktx:1.16.0")
}
